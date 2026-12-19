#include "ratelimit.h"
#include "platform.h"

void rl_init(rate_limiter_t *rl, double capacity, double refill_per_sec, double now)
{
    rl->capacity = capacity;
    rl->refill_per_sec = refill_per_sec;
    rl->tokens = capacity;          /* start full: a new client may burst */
    rl->last = now;
}

int rl_allow(rate_limiter_t *rl, double now)
{
    double elapsed = now - rl->last;

    if (elapsed > 0.0) {
        rl->tokens += elapsed * rl->refill_per_sec;   /* refill */
        if (rl->tokens > rl->capacity)
            rl->tokens = rl->capacity;                /* never above capacity */
        rl->last = now;
    }
    if (rl->tokens >= 1.0) {
        rl->tokens -= 1.0;
        return 1;
    }
    return 0;
}

double rl_now(void)
{
    LARGE_INTEGER freq, cnt;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&cnt);
    return (double)cnt.QuadPart / (double)freq.QuadPart;
}
