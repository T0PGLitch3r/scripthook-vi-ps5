#define SHVI_KLOGFILE_IMPL 1
#include "klogfile.h"

#include <stdarg.h>
#include <stdio.h>
#include <sys/stat.h>
#include <time.h>

int
shvi_klog_printf(const char *fmt, ...) {
    static int dir_made = 0;
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    klog_puts(line);
    if (!dir_made) {
        mkdir("/data/shvi", 0777);
        dir_made = 1;
    }
    FILE *f = fopen(SHVI_LOADER_LOG, "a");
    if (f) {
        fputs(line, f);
        if (n > 0) {
            size_t last = (size_t)n < sizeof line ? (size_t)n - 1 : sizeof line - 2;
            if (line[last] != '\n') fputc('\n', f);
        }
        fclose(f);
    }
    return n;
}

void
shvi_filelog_banner(void) {
    shvi_klog_printf("==== ScriptHookVI loader (%s build, %s) started, time %lld ====\n", "default",
                     SHVI_LOADER_VERSION, (long long)time(NULL));
}

void
mem_log(const char *fmt, ...) {
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    shvi_klog_printf("shvi: %s\n", line);
    FILE *f = fopen(SHVI_LOADER_LOG, "a");
    if (f) {
        fprintf(f, "%s\n", line);
        fclose(f);
    }
}
