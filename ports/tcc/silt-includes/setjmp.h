#pragma once
#include <stdint.h>
typedef uint64_t jmp_buf[13];
int setjmp(jmp_buf env);
void longjmp(jmp_buf env, int val);
