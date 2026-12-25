/*
 * xbased native core — logging (stderr, the log file).
 */
#include "native/core/nc.h"

#include <stdio.h>
#include <unistd.h>

/* the log's own file where stderr can't be turned into one (the Xbox: an
 * app there has no standard streams, so freopen left xbased.log empty) */
static FILE *g_log_file;

void nc_log_set_file(FILE *f)
{
    g_log_file = f;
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
    fwrite(buf, 1, (size_t)n, g_log_file ? g_log_file : stderr);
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
