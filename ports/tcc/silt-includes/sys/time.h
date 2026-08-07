#pragma once
#include <stdint.h>
typedef uint64_t time_t;
struct timeval { uint64_t tv_sec; uint64_t tv_usec; };
struct timezone { int tz_minuteswest; int tz_dsttime; };
int gettimeofday(struct timeval *tv, void *tz);
