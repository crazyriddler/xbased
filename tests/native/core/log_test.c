/*
 * The log's lines (native/core/log.c): one made on the guest's thread with
 * its MMX registers in use (the registers as they were, the line's decimals
 * right), and those a thread of the log's own writes: all of them, each
 * thread's in order, and nobody held while the file takes nothing.
 */
#include "native/core/nc.h"

#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#ifdef _WIN32
#include <io.h>
#define PIPE(p) _pipe(p, 4096, _O_BINARY)
#else
#define PIPE(p) pipe(p)
#endif

static int g_fail;

#define CHECK(c)                                                    \
    do {                                                            \
        if (!(c)) {                                                 \
            printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c);      \
            g_fail++;                                               \
        }                                                           \
    } while (0)

#ifdef __x86_64__
static void guest_line(FILE *f)
{
    uint64_t in[8], out[8];
    for (int i = 0; i < 8; i++) {
        in[i] = 0x0123456789ABCDEFull * (uint64_t)(i + 1);
    }
    __asm__ volatile("movq 0(%0), %%mm0; movq 8(%0), %%mm1; movq 16(%0), %%mm2; movq 24(%0), %%mm3;"
                     "movq 32(%0), %%mm4; movq 40(%0), %%mm5; movq 48(%0), %%mm6; movq 56(%0), %%mm7"
                     : : "r"(in) : "memory");
    nc_log("test", "%.1f us, %d of %s", 1234.56, 7, "it");
    __asm__ volatile("movq %%mm0, 0(%0); movq %%mm1, 8(%0); movq %%mm2, 16(%0); movq %%mm3, 24(%0);"
                     "movq %%mm4, 32(%0); movq %%mm5, 40(%0); movq %%mm6, 48(%0); movq %%mm7, 56(%0); emms"
                     : : "r"(out) : "memory");
    nc_log_flush(5000);
    CHECK(!memcmp(in, out, sizeof(in)));
    char line[128] = "";
    rewind(f);
    CHECK(fgets(line, sizeof(line), f) && !strcmp(line, "test: 1234.6 us, 7 of it\n"));
    printf("%s", line);
}
#endif

#define TELLERS 4
#define LINES 3000

static void *teller(void *arg)
{
    for (int i = 0; i < LINES; i++) {
        nc_log("t", "%d %d", (int)(intptr_t)arg, i);
    }
    return NULL;
}

static double secs(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

static void told_by_many(FILE *f)
{
    pthread_t t[TELLERS];
    for (int i = 0; i < TELLERS; i++) {
        pthread_create(&t[i], NULL, teller, (void *)(intptr_t)i);
    }
    for (int i = 0; i < TELLERS; i++) {
        pthread_join(t[i], NULL);
    }
    nc_log_flush(5000);
    int next[TELLERS] = {0}, who, n;
    bool right = true;
    char line[128];
    rewind(f);
    while (fgets(line, sizeof(line), f)) {
        right = right && sscanf(line, "t: %d %d", &who, &n) == 2 && who >= 0 && who < TELLERS && n == next[who]++;
    }
    for (int i = 0; i < TELLERS; i++) {
        right = right && next[i] == LINES;
    }
    CHECK(right);
}

static int g_pipe[2];
static unsigned g_got, g_out_of;

static void *reader(void *arg)
{
    FILE *r = fdopen(g_pipe[0], "rb");
    char line[256];
    while (r && fgets(line, sizeof(line), r) && strcmp(line, "end: of it\n")) {
        if (!sscanf(line, "xbased-log: %u lines left out", &g_out_of)) {
            g_got++;
        }
    }
    return arg;
}

/* A file that takes nothing for a while, as a disk that doesn't answer */
static void held_file(void)
{
    CHECK(PIPE(g_pipe) == 0);
    FILE *w = fdopen(g_pipe[1], "wb");
    setvbuf(w, NULL, _IONBF, 0);
    nc_log_set_file(w);
    const unsigned said = 20000;
    const double t0 = secs();
    for (unsigned i = 0; i < said; i++) {
        nc_log("held", "a line of some length, as most of them are: %u", i);
    }
    const double t = secs() - t0;
    nc_log_flush(50);                       /* (gives up) */
    printf("%u lines said in %.0f ms, the file held\n", said, t * 1000);
    CHECK(t < 2.0);
    pthread_t r;
    pthread_create(&r, NULL, reader, NULL);
    nc_log_flush(10000);
    nc_log("end", "of it");
    pthread_join(r, NULL);
    CHECK(g_out_of > 0 && g_got + g_out_of == said);
    nc_log_flush(5000);
}

int main(void)
{
    FILE *f = tmpfile(), *g = tmpfile(), *m = tmpfile();
    if (!f || !g || !m) {
        printf("skip: no temporary file\n");
        return 0;
    }
#ifdef __x86_64__
    nc_log_set_file(f);
    guest_line(f);
#endif
    nc_log_set_file(m);
    nc_log_start();
    told_by_many(m);
#ifdef __x86_64__
    nc_log_set_file(g);
    guest_line(g);
#endif
    held_file();
    printf(g_fail ? "%d checks failed\n" : "all passed\n", g_fail);
    return g_fail != 0;
}
