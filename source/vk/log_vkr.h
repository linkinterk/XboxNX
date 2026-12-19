/* log.h -- the levelled-logging interface the Vulkan core (nx/vk/vkr.c) was
 * written against (SSX3NX's src/log.h), reduced to what it uses. */
#ifndef H2NX_LOG_H
#define H2NX_LOG_H

enum { LOG_TRACE, LOG_DEBUG, LOG_INFO, LOG_WARN, LOG_ERROR, LOG_CRITICAL };

void log_msg(int level, const char *cat, const char *fmt, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 3, 4)))
#endif
    ;

#endif
