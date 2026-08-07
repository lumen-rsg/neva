//
// test_silt — Test the libsilt C library
//

#include "libsilt.h"

// Use a static buffer for formatted output (small stack)
static char buf[256];

int main(void) {
    // --- Test printf ---
    printf("=== libsilt test ===\n");
    printf("printf works!\n");

    // --- Test sprintf/snprintf ---
    sprintf(buf, "int: %d, hex: %x, str: %s", 42, 0xDEAD, "hello");
    printf("sprintf: %s\n", buf);

    snprintf(buf, sizeof(buf), "long: %ld, ptr: %p", (long)-12345, (void*)0x40000000);
    printf("snprintf: %s\n", buf);

    // --- Test malloc/free ---
    char* p = (char*)malloc(64);
    if (p) {
        strcpy(p, "malloc works!");
        printf("malloc: %s\n", p);
        free(p);
    } else {
        printf("malloc: FAILED\n");
    }

    // --- Test calloc ---
    int* arr = (int*)calloc(10, sizeof(int));
    if (arr) {
        int ok = 1;
        for (int i = 0; i < 10; i++) {
            if (arr[i] != 0) { ok = 0; break; }
        }
        printf("calloc: %s\n", ok ? "ok" : "FAILED");
        free(arr);
    }

    // --- Test realloc ---
    p = (char*)malloc(16);
    if (p) {
        strcpy(p, "realloc");
        p = (char*)realloc(p, 128);
        printf("realloc: %s (size increased)\n", p);
        free(p);
    }

    // --- Test string functions ---
    const char* test = "Hello, World!";
    char* dup = strdup(test);
    printf("strdup: %s\n", dup);
    free(dup);

    char* found = strchr(test, 'W');
    printf("strchr('W'): %s\n", found ? found : "NULL");

    found = strrchr(test, 'o');
    printf("strrchr('o'): %s\n", found ? found : "NULL");

    // --- Test strtol ---
    printf("strtol(\"42\"): %ld\n", strtol("42", NULL, 10));
    printf("strtol(\"0xFF\"): %ld\n", strtol("0xFF", NULL, 0));
    printf("strtol(\"077\"): %ld\n", strtol("077", NULL, 0));

    // --- Test ctype ---
    printf("isalpha('A'): %d\n", isalpha('A'));
    printf("isdigit('9'): %d\n", isdigit('9'));
    printf("isspace(' '): %d\n", isspace(' '));

    // --- Test file I/O ---
    printf("\nFile I/O test:\n");
    FILE* f = fopen("/tmp/silt_test.txt", "w");
    if (f) {
        fprintf(f, "Written by libsilt!\nLine 2: %d + %d = %d\n", 1, 2, 3);
        fclose(f);
        printf("  Write: ok\n");

        f = fopen("/tmp/silt_test.txt", "r");
        if (f) {
            char readbuf[128];
            int n = (int)fread(readbuf, 1, sizeof(readbuf) - 1, f);
            readbuf[n] = '\0';
            printf("  Read (%d bytes): %s", n, readbuf);
            fclose(f);
        } else {
            printf("  Read: FAILED to open\n");
        }
    } else {
        printf("  Write: FAILED to create file\n");
    }

    // --- Test setjmp/longjmp ---
    printf("\nsetjmp test: ");
    jmp_buf env;
    int jmp_val = setjmp(env);
    if (jmp_val == 0) {
        printf("set ");
        longjmp(env, 42);
    } else {
        printf("jmp returned %d\n", jmp_val);
    }

    printf("\n=== All tests complete ===\n");
    return 0;
}
