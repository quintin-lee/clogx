/**
 * @file rate_limit.c
 * @brief Token-bucket rate limiter for log messages.
 *
 * ## Algorithm: Token Bucket
 *
 * Each rate limiter instance maintains:
 * - `rl_tokens`: current available tokens (double, updated lazily)
 * - `rl_last_update_ms`: timestamp of last token replenishment
 * - `rl_max_tokens`: maximum tokens (burst size)
 * - `rl_fill_rate`: tokens per millisecond (sustained throughput)
 *
 * On each call to `log_rate_limit_allow_for`:
 * 1. Fast-path: if rate limiting is disabled, return true without locking.
 * 2. Compute elapsed time since `rl_last_update_ms`.
 * 3. Refill tokens: `rl_tokens += elapsed * rl_fill_rate` (capped at `rl_max_tokens`).
 * 4. If `rl_tokens >= 1.0`, consume one token and allow the log call.
 * 5. Otherwise, suppress the log call and return false.
 *
 * ## Configuration
 *
 * Rate limits are configured via `log_config_t`:
 * - `rate_limit_enable`: master switch
 * - `rate_limit_max_per_sec`: sustained refill rate (events/second)
 * - `rate_limit_burst`: bucket capacity (max burst)
 *
 * ## Thread Safety
 *
 * When rate limiting is **disabled**, `log_rate_limit_allow_for` takes a
 * lock-free fast-path and returns true without acquiring any mutex.
 * When **enabled**, the token-bucket state is protected by
 * `logger->rl_mutex` (a normal mutex, not lock-free CAS — the bucket
 * requires a read-modify-write on `rl_tokens`, which cannot be done
 * correctly with a single CAS because refill depends on elapsed time).
 *
 * `log_rate_limit_init_for` / `log_rate_limit_reset_for` are NOT safe to
 * call concurrently with `log_rate_limit_allow_for`; initialise or reset
 * while the logger is quiesced.
 */

#include "clog_port.h"
#include "log_internal.h"
#include "log_rate_limit.h"

/**
 * @brief Get current time in milliseconds via platform abstraction.
 *
 * @return Monotonic timestamp in milliseconds.
 */
static uint64_t get_now_ms(void)
{
    return clog_get_now_ms();
}

/* ── Singleton wrappers ── */

void log_rate_limit_init(bool enable, int max_per_sec, int burst)
{
    log_rate_limit_init_for(&g_default_logger, enable, max_per_sec, burst);
}

bool log_rate_limit_allow(uint64_t *out_suppressed_count)
{
    return log_rate_limit_allow_for(&g_default_logger, out_suppressed_count);
}

void log_rate_limit_reset(void)
{
    log_rate_limit_reset_for(&g_default_logger);
}

uint64_t log_rate_limit_get_total_suppressed(void)
{
    return log_rate_limit_get_total_suppressed_for(&g_default_logger);
}

/* ── Instance variants ── */

/**
 * @brief Initialise the token-bucket rate limiter for a logger instance.
 *
 * Computes the fill rate as max_per_sec / 1000 (tokens per millisecond)
 * and sets the initial burst capacity. If enable is false or the
 * parameters are invalid, rate limiting is disabled (all messages pass).
 *
 * @param logger       Logger instance.
 * @param enable       Enable rate limiting (false disables it).
 * @param max_per_sec  Sustained throughput (messages/second).
 * @param burst        Maximum burst size (bucket capacity).
 */
void log_rate_limit_init_for(logger_t *logger, bool enable, int max_per_sec, int burst)
{
    clog_mutex_lock(&logger->rl_mutex);
    logger->rl_enabled = enable;
    if (enable && max_per_sec > 0 && burst > 0) {
        logger->rl_max_tokens       = (double)burst;
        logger->rl_tokens           = (double)burst;
        logger->rl_fill_rate        = (double)max_per_sec / 1000.0;
        logger->rl_last_update_ms   = get_now_ms();
        logger->rl_suppressed_count = 0;
    } else {
        logger->rl_enabled = false;
    }
    clog_mutex_unlock(&logger->rl_mutex);
}

/**
 * @brief Check whether the current log call should be allowed by the rate limiter.
 *
 * Implements the token-bucket algorithm:
 * 1. Refill tokens based on elapsed time since last update.
 * 2. If tokens >= 1.0, consume one token and allow the call.
 * 3. Otherwise, suppress the call and increment the suppressed counter.
 *
 * When a burst of messages is suppressed and then a message IS allowed,
 * the suppressed count is returned via @p out_suppressed_count so the
 * caller can emit a "suppressed N messages" warning.
 *
 * @param logger                Logger instance.
 * @param out_suppressed_count  Output: count of messages suppressed since last allow.
 * @return true if the message is allowed, false if suppressed.
 */
bool log_rate_limit_allow_for(logger_t *logger, uint64_t *out_suppressed_count)
{
    if (out_suppressed_count) {
        *out_suppressed_count = 0;
    }
    if (!logger->rl_enabled) {
        return true;
    }
    clog_mutex_lock(&logger->rl_mutex);
    if (!logger->rl_enabled) {
        clog_mutex_unlock(&logger->rl_mutex);
        return true;
    }
    uint64_t now_ms = get_now_ms();
    if (now_ms > logger->rl_last_update_ms) {
        double elapsed_ms = (double)(now_ms - logger->rl_last_update_ms);
        logger->rl_tokens += elapsed_ms * logger->rl_fill_rate;
        if (logger->rl_tokens > logger->rl_max_tokens) {
            logger->rl_tokens = logger->rl_max_tokens;
        }
        logger->rl_last_update_ms = now_ms;
    }
    if (logger->rl_tokens >= 1.0) {
        logger->rl_tokens -= 1.0;
        if (logger->rl_suppressed_count > 0) {
            if (out_suppressed_count) {
                *out_suppressed_count = logger->rl_suppressed_count;
            }
            logger->rl_suppressed_count = 0;
        }
        clog_mutex_unlock(&logger->rl_mutex);
        return true;
    } else {
        logger->rl_suppressed_count++;
        logger->rl_total_suppressed++;
        clog_mutex_unlock(&logger->rl_mutex);
        return false;
    }
}

void log_rate_limit_reset_for(logger_t *logger)
{
    clog_mutex_lock(&logger->rl_mutex);
    logger->rl_enabled          = false;
    logger->rl_tokens           = 0.0;
    logger->rl_max_tokens       = 0.0;
    logger->rl_fill_rate        = 0.0;
    logger->rl_last_update_ms   = 0;
    logger->rl_suppressed_count = 0;
    logger->rl_total_suppressed = 0;
    clog_mutex_unlock(&logger->rl_mutex);
}

uint64_t log_rate_limit_get_total_suppressed_for(logger_t *logger)
{
    clog_mutex_lock(&logger->rl_mutex);
    uint64_t count = logger->rl_total_suppressed;
    clog_mutex_unlock(&logger->rl_mutex);
    return count;
}
