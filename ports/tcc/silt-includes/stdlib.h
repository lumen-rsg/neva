#pragma once
#include <stddef.h>
#include <stdint.h>

void *malloc(size_t size);
void free(void *ptr);
void *realloc(void *ptr, size_t size);
void *calloc(size_t nmemb, size_t size);
void exit(int code) __attribute__((noreturn));
void abort(void) __attribute__((noreturn));
long strtol(const char *nptr, char **endptr, int base);
unsigned long strtoul(const char *nptr, char **endptr, int base);
double strtod(const char *nptr, char **endptr);
int atoi(const char *n);
long atol(const char *s);
int abs(int x);
void qsort(void *base, size_t nmemb, size_t size, int (*cmp)(const void *, const void *));
char *getenv(const char *name);
int atexit(void (*func)(void));
int system(const char *cmd);
char *realpath(const char *path, char *resolved);
