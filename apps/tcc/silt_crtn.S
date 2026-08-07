// Empty crti.o for Silt OS — no .init/.fini sections needed
// TCC expects this file to exist but we don't need any init code
        .section .init
        .section .fini
