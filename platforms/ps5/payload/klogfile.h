/* Loader logging to the kernel log AND /data/shvi/loader.log.
 *
 * The build force-includes this header into every payload source (-include klogfile.h), so each
 * klog_printf in the loader also lands in the log file, where it survives for reading over FTP without
 * a klog listener. */
#ifndef SHVI_PS5_KLOGFILE_H
#define SHVI_PS5_KLOGFILE_H

#include <ps5/klog.h>

#define SHVI_LOADER_VERSION "2026-12-15 v15.5-noptrace"
#define SHVI_LOADER_LOG "/data/shvi/loader.log"

#ifdef __cplusplus
extern "C" {
#endif

/* printf to klog and append the line to SHVI_LOADER_LOG (a newline is added when missing). */
int shvi_klog_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* Writes the "==== ScriptHookVI loader ... started ====" separator line. */
void shvi_filelog_banner(void);

/* A memory-budget line: "shvi: <text>" to klog, and the bare text to the log file as well. */
void mem_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#ifdef __cplusplus
}
#endif

#ifndef SHVI_KLOGFILE_IMPL
#undef klog_printf
#define klog_printf shvi_klog_printf
#endif

#endif /* SHVI_PS5_KLOGFILE_H */
