//
// Minimal system headers for TCC on Silt OS
//
// These redirect standard library includes to libsilt.
// TCC's own source code includes <stdlib.h>, <stdio.h>, etc.
//

// stdarg.h — provided by compiler builtins
#pragma once
typedef __builtin_va_list va_list;
#define va_start(v, l) __builtin_va_start(v, l)
#define va_end(v) __builtin_va_end(v)
#define va_arg(v, t) __builtin_va_arg(v, t)
#define va_copy(d, s) __builtin_va_copy(d, s)
