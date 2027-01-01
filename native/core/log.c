/*
 * xbased native core — logging (stderr, the log file).
 */
#include "native/core/nc.h"

#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

/* the log's own file where stderr can't be turned into one (the Xbox: an
 * app there has no standard streams, so freopen left xbased.log empty) */
static FILE *g_log_file;

void nc_log_set_file(FILE *f)
{
    g_log_file = f;
}

static FILE *log_file(void)
{
    return g_log_file ? g_log_file : stderr;
}

/* ---- to the file ----
 * A thread of the log's own writes the lines. Written by whoever says them,
 * a disk that takes seconds to answer stopped the console: its CPU tells the
 * frame rate from inside Direct3D's interrupt, and every other interrupt
 * waited behind it. The sound went on over the same second of music
 * meanwhile, and from then on the game wrote what came next out of its
 * place: Crash Twinsanity stood still for three seconds and its music was in
 * pieces until the end (#693). */
#define LOG_KEEP (256u << 10)
static struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    char text[2][LOG_KEEP];     /* what is said since the last write, and what that one writes */
    unsigned cur;
    size_t n;                   /* bytes in text[cur] */
    unsigned lost;              /* lines with no room there */
    bool on, idle;
    uint64_t said, written;     /* bytes so far (atomic: nc_log_flush takes no lock) */
} g_out = {.mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER};

static void line_out(const char *s, size_t n)
{
    if (!__atomic_load_n(&g_out.on, __ATOMIC_ACQUIRE)) {
        fwrite(s, 1, n, log_file());
        return;
    }
    pthread_mutex_lock(&g_out.mu);
    if (n <= LOG_KEEP - g_out.n) {
        memcpy(g_out.text[g_out.cur] + g_out.n, s, n);
        g_out.n += n;
        __atomic_add_fetch(&g_out.said, n, __ATOMIC_RELEASE);
    } else {
        g_out.lost++;
    }
    const bool wake = g_out.idle;
    g_out.idle = false;
    pthread_mutex_unlock(&g_out.mu);
    if (wake) {
        pthread_cond_signal(&g_out.cv);
    }
}

static void *log_thread(void *arg)
{
    pthread_mutex_lock(&g_out.mu);
    for (;;) {
        while (!g_out.n) {
            g_out.idle = true;
            pthread_cond_wait(&g_out.cv, &g_out.mu);
        }
        const char *s = g_out.text[g_out.cur];
        const size_t n = g_out.n;
        const unsigned lost = g_out.lost;
        g_out.cur ^= 1;
        g_out.n = 0;
        g_out.lost = 0;
        pthread_mutex_unlock(&g_out.mu);
        fwrite(s, 1, n, log_file());
        if (lost) {
            fprintf(log_file(), "xbased-log: %u lines left out, the disk too busy to take them\n", lost);
        }
        __atomic_add_fetch(&g_out.written, n, __ATOMIC_RELEASE);
        pthread_mutex_lock(&g_out.mu);
    }
    return arg;
}

static uint64_t log_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

/* (from a crash's handler too, a signal's: nothing here that one can't call) */
void nc_log_flush(unsigned ms)
{
    const uint64_t said = __atomic_load_n(&g_out.said, __ATOMIC_ACQUIRE), t0 = log_ms();
    while (__atomic_load_n(&g_out.written, __ATOMIC_ACQUIRE) < said && log_ms() - t0 < ms) {
        const struct timespec ts = {0, 1000000};
        nanosleep(&ts, NULL);
    }
}

static void log_end(void)
{
    nc_log_flush(1000);
}

#ifdef _WIN32
static void on_abort(int sig)
{
    nc_log_flush(1000);
}
#endif

void nc_log_start(void)
{
    pthread_t t;
    if (g_out.on || pthread_create(&t, NULL, log_thread, NULL) != 0) {
        return;
    }
    pthread_setname_np(t, "xbased-log");
    pthread_detach(t);
    __atomic_store_n(&g_out.on, true, __ATOMIC_RELEASE);
    atexit(log_end);
#ifdef _WIN32
    signal(SIGABRT, on_abort);          /* (abort() goes past the crash's handler there) */
#endif
}

/* A line in one write: fprintf to the unbuffered stream wrote it a byte at
 * a time, each byte a write at the end of the file and a trip to the server
 * from a network folder, 300,000 of them in a boot (#770); and the dashboard
 * and the game, both writing the file, mixed each other's lines.
 *
 * The guest's x87 and MMX registers stay in the processor's while the core
 * works on its thread (cpu_x86.cpp save_state), and MinGW's printf makes
 * its decimals on the x87: a %f logged there with the guest's MMX registers
 * in use read "nan", and left a value of its own in one of them. They are
 * put aside for it. */
void nc_vlog(const char *tag, const char *fmt, va_list ap)
{
    char buf[1200];
    int n = snprintf(buf, 160, "%s: ", tag);
    n = n < 0 ? 0 : n < 160 ? n : 159;
#ifdef __x86_64__
    uint8_t x87[108];
    __asm__ volatile("fnsave %0" : "=m"(x87));
#endif
    const int m = vsnprintf(buf + n, 1024, fmt, ap);
#ifdef __x86_64__
    __asm__ volatile("frstor %0" : : "m"(x87));
#endif
    n += m < 0 ? 0 : m < 1024 ? m : 1023;
    buf[n++] = '\n';
    line_out(buf, (size_t)n);
}

void nc_log(const char *tag, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    nc_vlog(tag, fmt, ap);
    va_end(ap);
}

void nc_dump_line(int fd, const char *line, size_t len)
{
    if (fd >= 0) {
        write(fd, line, len);
        return;
    }
    char tag[64] = "xbased-native";
    const char *colon = memchr(line, ':', len);
    if (colon && (size_t)(colon - line) < sizeof(tag)) {
        memcpy(tag, line, (size_t)(colon - line));
        tag[colon - line] = '\0';
        len -= (size_t)(colon - line) + 1;
        line = colon + 1;
    }
    while (len && *line == ' ') {
        line++;
        len--;
    }
    while (len && line[len - 1] == '\n') {
        len--;
    }
    nc_log(tag, "%.*s", (int)len, line);
}
