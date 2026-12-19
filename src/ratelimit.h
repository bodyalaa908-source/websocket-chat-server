/*
 * ratelimit.h - Token Bucket rate limiter (bonus feature).
 *
 * A bucket holds up to `capacity` tokens and is refilled continuously at
 * `refill_per_sec` tokens/second. Every message costs one token. If the
 * bucket is empty the message is rejected. Effect: short bursts are allowed
 * (up to capacity), but the long-term rate can never exceed refill_per_sec.
 *
 * The time is passed IN (not read inside), so the algorithm is pure and can
 * be unit-tested deterministically.
 */
#ifndef RATELIMIT_H
#define RATELIMIT_H

typedef struct {
    double tokens;          /* tokens available right now          */
    double capacity;        /* maximum tokens (burst size)         */
    double refill_per_sec;  /* sustained rate                      */
    double last;            /* time (seconds) of the last update   */
} rate_limiter_t;

void   rl_init(rate_limiter_t *rl, double capacity, double refill_per_sec, double now);

/* Returns 1 and consumes a token if allowed, 0 if the bucket is empty. */
int    rl_allow(rate_limiter_t *rl, double now);

/* Monotonic clock in seconds (QueryPerformanceCounter). */
double rl_now(void);

#endif /* RATELIMIT_H */
