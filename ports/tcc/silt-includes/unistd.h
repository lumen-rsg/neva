#pragma once
#include <stddef.h>

typedef long ssize_t;

int open(const char *path, int flags, ...);
int close(int fd);
ssize_t read(int fd, void *buf, size_t count);
ssize_t write(int fd, const void *buf, size_t count);
long lseek(int fd, long offset, int whence);
int unlink(const char *path);
int mkdir(const char *path, unsigned mode);
int rmdir(const char *path);
int rename(const char *old, const char *new);
int getpid(void);
int getpgrp(void);
int getpgid(int pid);
int getsid(int pid);
int setpgid(int pid, int process_group);
int setsid(void);
