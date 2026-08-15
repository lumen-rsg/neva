//
// libsilt — Extended C library for Silt OS (neva microkernel)
//
// Provides malloc/free, printf, file I/O, string functions, setjmp, etc.
// Built on top of libneva's raw syscall wrappers.
//

#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>

// ============================================================================
// NULL and limits
// ============================================================================

#ifndef NULL
#define NULL ((void*)0)
#endif

#define EOF (-1)
#define BUFSIZ 8192

// ============================================================================
// File access modes
// ============================================================================

#define O_RDONLY 0
#define O_WRONLY 1
#define O_RDWR   2
#define O_CREAT  4
#define O_TRUNC  8
#define O_APPEND 16

// Seek origins
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2

// ============================================================================
// FILE type (wraps neva VFS handle)
// ============================================================================

typedef struct SiltFile {
    uint32_t file_handle;   // VFS file handle (from VFS_RPC_OPEN)
    int      pos;           // Current file position (tracked in userspace)
    int      size;          // File size (cached)
    int      flags;         // O_RDONLY, O_WRONLY, etc.
    int      eof;           // EOF flag
    int      error;         // Error flag
    char     ungetbuf;      // Ungetc buffer
    int      has_unget;     // Whether ungetbuf is valid
} FILE;

// Standard streams (extern, defined in stdio.c)
extern FILE* stdin;
extern FILE* stdout;
extern FILE* stderr;

// ============================================================================
// Heap allocator (heap.c)
// ============================================================================

void* malloc(size_t size);
void  free(void* ptr);
void* realloc(void* ptr, size_t size);
void* calloc(size_t nmemb, size_t size);

// ============================================================================
// String functions (string.c)
// ============================================================================

// libneva already provides: strlen, strcmp, strncmp, memcpy, memset, memcmp, memmove

char* strchr(const char* s, int c);
char* strrchr(const char* s, int c);
char* strcpy(char* dest, const char* src);
char* strncpy(char* dest, const char* src, size_t n);
char* strcat(char* dest, const char* src);
char* strncat(char* dest, const char* src, size_t n);
char* strdup(const char* s);
char* strndup(const char* s, size_t n);
size_t strspn(const char* s, const char* accept);
size_t strcspn(const char* s, const char* reject);

// ============================================================================
// stdlib functions (stdlib.c)
// ============================================================================

long   strtol(const char* s, char** endptr, int base);
unsigned long strtoul(const char* s, char** endptr, int base);
int    atoi(const char* s);
void   exit(int code);
void   abort(void);

// ============================================================================
// Process groups and sessions (process.c)
// ============================================================================

int getpgrp(void);
int getpgid(int pid);
int getsid(int pid);
int setpgid(int pid, int process_group);
int setsid(void);
int killpg(int process_group, int signal_number);

// ============================================================================
// ctype functions (ctype.c)
// ============================================================================

int isalpha(int c);
int isdigit(int c);
int isalnum(int c);
int isspace(int c);
int isupper(int c);
int islower(int c);
int isprint(int c);
int isxdigit(int c);
int toupper(int c);
int tolower(int c);

// ============================================================================
// stdio functions (stdio.c)
// ============================================================================

// File I/O
FILE* fopen(const char* path, const char* mode);
int   fclose(FILE* f);
size_t fread(void* buf, size_t size, size_t nmemb, FILE* f);
size_t fwrite(const void* buf, size_t size, size_t nmemb, FILE* f);
int   fseek(FILE* f, long offset, int whence);
long  ftell(FILE* f);
void  rewind(FILE* f);
int   feof(FILE* f);
int   ferror(FILE* f);
int   fgetc(FILE* f);
int   fputc(int c, FILE* f);
char* fgets(char* buf, int size, FILE* f);
int   fputs(const char* s, FILE* f);
int   ungetc(int c, FILE* f);
int   remove(const char* path);

// Formatted output
int printf(const char* fmt, ...);
int fprintf(FILE* f, const char* fmt, ...);
int sprintf(char* buf, const char* fmt, ...);
int snprintf(char* buf, size_t size, const char* fmt, ...);
int vsnprintf(char* buf, size_t size, const char* fmt, va_list ap);

// ============================================================================
// setjmp/longjmp (setjmp.S)
// ============================================================================

typedef uint64_t jmp_buf[13];

int  setjmp(jmp_buf env);
void longjmp(jmp_buf env, int val);
