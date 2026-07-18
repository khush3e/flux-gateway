/* src/log.h — Phase 2 stubs write to stderr. Phase 6 adds levels + formatting. */
#pragma once
#include <stdio.h>

#define log_info(fmt, ...)  fprintf(stderr, "[INFO]  " fmt "\n", ##__VA_ARGS__)
#define log_warn(fmt, ...)  fprintf(stderr, "[WARN]  " fmt "\n", ##__VA_ARGS__)
#define log_error(fmt, ...) fprintf(stderr, "[ERROR] " fmt "\n", ##__VA_ARGS__)
#define log_debug(fmt, ...) /* no-op in Phase 2 */
