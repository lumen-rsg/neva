// Test string literals and global variable GOT access
void neva_putc(char c);

static void print(const char *s) {
    while (*s) neva_putc(*s++);
}

int main(void) {
    // Test string literal (GOT access)
    print("Hello from TCC on Silt!\n");

    // Test arithmetic
    int a = 21;
    int b = a * 2;
    if (b == 42) {
        print("ARITH OK\n");
    }

    return 42;
}
