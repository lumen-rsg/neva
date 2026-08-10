//
// Signal definitions for Neva OS
//
// POSIX-subset signal delivery for user-space processes.
//

#pragma once
#include <stdint.h>

// Signal numbers
#define SIGHUP    1
#define SIGINT    2
#define SIGBUS    7
#define SIGKILL   9
#define SIGSEGV   11
#define SIGTERM   15
#define SIGUSR1   16
#define SIGUSR2   17
#define NSIG      18

// Signal handler type
typedef void (*sighandler_t)(int sig);

// Special handler values
#define SIG_DFL  ((sighandler_t)0)   // Default action (terminate)
#define SIG_IGN  ((sighandler_t)1)   // Ignore signal
