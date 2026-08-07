//
// guitest — Test GUI application for Neva OS display server
//
// Creates a surface, draws colored rectangles, and responds to input.
//

#include "libdeco.h"

void main(void) {
    neva_print("guitest: connecting to compositor...\n");

    uint32_t comp_pid = deco_connect();
    if (comp_pid == 0) {
        neva_print("guitest: compositor not found\n");
        sys_exit(1);
    }

    neva_print("guitest: compositor found at pid=");
    // Print PID
    {
        static char buf[12];
        int pos = 0;
        uint32_t v = comp_pid;
        char tmp[12];
        int tlen = 0;
        if (v == 0) { tmp[tlen++] = '0'; } else {
            while (v > 0) { tmp[tlen++] = '0' + (v % 10); v /= 10; }
        }
        for (int i = tlen - 1; i >= 0; i--) buf[pos++] = tmp[i];
        buf[pos] = 0;
        neva_print(buf);
    }
    neva_print("\n");

    // Create a 320x200 surface
    uint32_t* pixels;
    uint32_t shm_h = deco_create_surface(comp_pid, 320, 200, &pixels);
    if (shm_h == 0 || !pixels) {
        neva_print("guitest: failed to create surface\n");
        sys_exit(1);
    }

    neva_print("guitest: surface created\n");

    // Draw a colorful test pattern
    for (uint32_t y = 0; y < 200; y++) {
        for (uint32_t x = 0; x < 320; x++) {
            uint8_t r = (uint8_t)((x * 255) / 320);
            uint8_t g = (uint8_t)((y * 255) / 200);
            uint8_t b = (uint8_t)(((x + y) * 255) / 520);
            pixels[y * 320 + x] = (uint32_t)(0xFF000000 | (b << 16) | (g << 8) | r);
        }
    }

    // Commit the full surface
    deco_commit(comp_pid, 0, 0, 320, 200);

    neva_print("guitest: pattern drawn, waiting for input...\n");

    // Main loop: poll for input and update
    uint32_t frame = 0;
    while (1) {
        // Check keyboard
        uint64_t key = deco_get_keyboard(comp_pid);
        if (key != 0) {
            uint16_t type = (uint16_t)(key >> 48);
            uint16_t code = (uint16_t)(key >> 32);
            uint32_t value = (uint32_t)(key & 0xFFFFFFFF);
            (void)type;
            (void)code;
            (void)value;

            // On any key, redraw with shifted colors
            for (uint32_t y = 0; y < 200; y++) {
                for (uint32_t x = 0; x < 320; x++) {
                    uint8_t r = (uint8_t)(((x + frame * 10) * 255) / 320);
                    uint8_t g = (uint8_t)(((y + frame * 5) * 255) / 200);
                    uint8_t b = (uint8_t)(128 + 127 * ((frame & 1) ? 1 : 0));
                    pixels[y * 320 + x] = (uint32_t)(0xFF000000 | (b << 16) | (g << 8) | r);
                }
            }
            deco_commit(comp_pid, 0, 0, 320, 200);
            frame++;
        }

        // Check mouse
        uint64_t mouse = deco_get_mouse(comp_pid);
        (void)mouse;

        sys_yield();
    }
}
