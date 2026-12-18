#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
#include <cpos.h>

extern "C" {
#include "doomtype.h"
#include "doomkeys.h"
#include "doomgeneric.h"
#include "d_event.h"
}

extern "C" void CPOS_PumpAudio();

extern "C" int system(const char* cmd) {
    (void)cmd;
    return -1;
}

extern "C" {
    FILE* __real_fopen(const char* path, const char* mode);
    size_t __real_fread(void* ptr, size_t size, size_t nmemb, FILE* stream);
    int __real_fseek(FILE* stream, long offset, int whence);
    long __real_ftell(FILE* stream);
    int __real_fclose(FILE* stream);
}

namespace {
    uint8_t* g_wad_buf = nullptr;
    long g_wad_size = 0;
    long g_wad_pos = 0;
    FILE* const WAD_FAKE_FP = reinterpret_cast<FILE*>(0x1);
}

extern "C" FILE* __wrap_fopen(const char* path, const char* mode) {
    if (path && std::strstr(path, "doom1.wad") && mode && mode[0] == 'r') {
        if (!g_wad_buf) {
            FILE* f = __real_fopen(path, mode);
            if (!f) return nullptr;
            __real_fseek(f, 0, SEEK_END);
            g_wad_size = __real_ftell(f);
            __real_fseek(f, 0, SEEK_SET);
            g_wad_buf = static_cast<uint8_t*>(std::malloc(g_wad_size));
            if (g_wad_buf) {
                __real_fread(g_wad_buf, 1, g_wad_size, f);
            }
            __real_fclose(f);
        }
        if (g_wad_buf) {
            g_wad_pos = 0;
            return WAD_FAKE_FP;
        }
    }
    return __real_fopen(path, mode);
}

extern "C" size_t __wrap_fread(void* ptr, size_t size, size_t nmemb, FILE* stream) {
    if (stream == WAD_FAKE_FP) {
        size_t bytes = size * nmemb;
        if (g_wad_pos >= g_wad_size || size == 0) return 0;
        size_t avail = static_cast<size_t>(g_wad_size - g_wad_pos);
        if (bytes > avail) bytes = avail;
        std::memcpy(ptr, g_wad_buf + g_wad_pos, bytes);
        g_wad_pos += static_cast<long>(bytes);
        return bytes / size;
    }
    return __real_fread(ptr, size, nmemb, stream);
}

extern "C" int __wrap_fseek(FILE* stream, long offset, int whence) {
    if (stream == WAD_FAKE_FP) {
        long next = g_wad_pos;
        if (whence == SEEK_SET) next = offset;
        else if (whence == SEEK_CUR) next += offset;
        else if (whence == SEEK_END) next = g_wad_size + offset;
        if (next < 0) next = 0;
        if (next > g_wad_size) next = g_wad_size;
        g_wad_pos = next;
        return 0;
    }
    return __real_fseek(stream, offset, whence);
}

extern "C" long __wrap_ftell(FILE* stream) {
    if (stream == WAD_FAKE_FP) return g_wad_pos;
    return __real_ftell(stream);
}

extern "C" int __wrap_fclose(FILE* stream) {
    if (stream == WAD_FAKE_FP) return 0;
    return __real_fclose(stream);
}

namespace {
    cpos::gui::Window g_win;

    struct KeyItem {
        int pressed;
        unsigned char key;
    };

    constexpr int KEY_QUEUE_CAP = 64;
    KeyItem g_key_queue[KEY_QUEUE_CAP];
    int g_kq_head = 0;
    int g_kq_tail = 0;

    // Mouse aiming state
    constexpr int MOUSE_TURN_SCALE = 5;   // Horizontal sensitivity multiplier
    constexpr int EDGE_TURN_MARGIN = 20;  // Pixels from left/right edge for 360-degree turning
    constexpr int EDGE_TURN_SPEED  = 18;  // Continuous turn delta per frame near window edge

    bool g_mouse_has_pos = false;
    int32_t g_mouse_last_x = 0;
    int32_t g_mouse_accum_dx = 0;
    uint32_t g_mouse_buttons = 0;
    bool g_mouse_buttons_dirty = false;

    void push_key(int pressed, unsigned char doom_key) {
        if (doom_key == 0) return;
        int next = (g_kq_tail + 1) % KEY_QUEUE_CAP;
        if (next == g_kq_head) return; // queue full
        g_key_queue[g_kq_tail] = { pressed, doom_key };
        g_kq_tail = next;
    }

    unsigned char scancode_to_doom_key(uint32_t raw_sc) {
        // Handle common extended scancode encodings (0xE048, 0x148, or 0x80 | sc)
        uint32_t sc = raw_sc;
        if ((sc & 0xFF00u) == 0xE000u || (sc & 0xFF00u) == 0x0100u) {
            sc &= 0xFFu;
        } else if (sc >= 0xC8 && sc <= 0xD0) {
            sc &= 0x7Fu;
        }

        switch (sc) {
            case 0x01: return KEY_ESCAPE;
            case 0x1C: return KEY_ENTER;
            case 0x0F: return KEY_TAB;
            case 0x0E: return KEY_BACKSPACE;

            // Movement: Arrow keys + W/S
            case 0x48:
            case 0x11: return KEY_UPARROW;    // Up / W
            case 0x50:
            case 0x1F: return KEY_DOWNARROW;  // Down / S

            // Turn Left / Right: Left/Right Arrows + Q/J/L
            case 0x4B:
            case 0x10:
            case 0x24: return KEY_LEFTARROW;  // Left Arrow / Q / J
            case 0x4D:
            case 0x26: return KEY_RIGHTARROW; // Right Arrow / L

            // Strafe Left / Right: A / D
            case 0x1E: return KEY_STRAFE_L;   // A
            case 0x20: return KEY_STRAFE_R;   // D

            // Fire: Left/Right Ctrl (0x1D) or F (0x21) or K (0x25)
            case 0x1D:
            case 0x21:
            case 0x25: return KEY_FIRE;

            // Use / Open Door: Space (0x39) or E (0x12)
            case 0x39:
            case 0x12: return KEY_USE;

            // Run: Left/Right Shift
            case 0x2A:
            case 0x36: return KEY_RSHIFT;

            // Alt (Strafe modifier)
            case 0x38: return KEY_RALT;

            // Weapons 1..7 & Y/N prompts
            case 0x02: return '1';
            case 0x03: return '2';
            case 0x04: return '3';
            case 0x05: return '4';
            case 0x06: return '5';
            case 0x07: return '6';
            case 0x08: return '7';
            case 0x0C: return '-';
            case 0x0D: return '=';
            case 0x15: return 'y';
            case 0x31: return 'n';

            // Function keys (F1..F10)
            case 0x3B: return KEY_F1;
            case 0x3C: return KEY_F2;
            case 0x3D: return KEY_F3;
            case 0x3E: return KEY_F4;
            case 0x3F: return KEY_F5;
            case 0x40: return KEY_F6;
            case 0x41: return KEY_F7;
            case 0x42: return KEY_F8;
            case 0x43: return KEY_F9;
            case 0x44: return KEY_F10;
            default:   return 0;
        }
    }

    void pump_events() {
        cpos::sys::IpcMessage ev{};
        while (cpos::sys::ipc_recv(&ev, false) > 0) {
            if (ev.type == cpos::sys::MSG_WIN_CLOSE) {
                std::exit(0);
            } else if (ev.type == cpos::sys::MSG_KEY_EVENT) {
                if (ev.a0 == 0xE0) continue; // ignore raw 0xE0 prefix byte if sent separately
                unsigned char dk = scancode_to_doom_key(static_cast<uint32_t>(ev.a0));
                if (dk == 0 && ev.a1 != 0) {
                    std::printf("DOOM unmapped key scancode: 0x%llx\n", (unsigned long long)ev.a0);
                }
                push_key(ev.a1 != 0 ? 1 : 0, dk);
            } else if (ev.type == cpos::sys::MSG_MOUSE_EVENT) {
                int32_t mx = static_cast<int32_t>(ev.a0);
                uint32_t btns = static_cast<uint32_t>(ev.a2);

                if (g_mouse_has_pos) {
                    g_mouse_accum_dx += (mx - g_mouse_last_x);
                } else {
                    g_mouse_has_pos = true;
                }
                g_mouse_last_x = mx;

                if (btns != g_mouse_buttons) {
                    g_mouse_buttons = btns;
                    g_mouse_buttons_dirty = true;
                }
            }
        }
    }

    void flush_mouse_event() {
        int32_t dx = g_mouse_accum_dx * MOUSE_TURN_SCALE;
        g_mouse_accum_dx = 0;

        // Continuous edge-turning so you can spin 360 degrees without cursor lock
        if (g_mouse_has_pos) {
            if (g_mouse_last_x <= EDGE_TURN_MARGIN) {
                dx -= EDGE_TURN_SPEED;
            } else if (g_mouse_last_x >= DOOMGENERIC_RESX - 1 - EDGE_TURN_MARGIN) {
                dx += EDGE_TURN_SPEED;
            }
        }

        if (dx != 0 || g_mouse_buttons_dirty) {
            event_t mev{};
            mev.type  = ev_mouse;
            mev.data1 = static_cast<int>(g_mouse_buttons & 0x7u); // bit 0=fire, 1=strafe, 2=forward
            mev.data2 = static_cast<int>(dx);
            mev.data3 = 0; // Keep vertical mouse movement off (modern horizontal aiming)
            D_PostEvent(&mev);
            g_mouse_buttons_dirty = false;
        }
    }
}

extern "C" void DG_Init() {
    if (!g_win.create("DOOM - ComputiOS", DOOMGENERIC_RESX, DOOMGENERIC_RESY)) {
        std::printf("DOOM: failed to create window!\n");
        std::exit(1);
    }
    g_win.surface.clear(0xFF000000);
    g_win.present();
}

extern "C" void DG_DrawFrame() {
    pump_events();
    flush_mouse_event();
    CPOS_PumpAudio();

    const uint32_t* src = reinterpret_cast<const uint32_t*>(DG_ScreenBuffer);
    uint32_t* dst = g_win.surface.pixels;
    const size_t count = static_cast<size_t>(DOOMGENERIC_RESX) * static_cast<size_t>(DOOMGENERIC_RESY);

    for (size_t i = 0; i < count; ++i) {
        dst[i] = src[i] | 0xFF000000u;
    }
    g_win.present();
    cpos::sys::yield();
}

extern "C" void DG_SleepMs(uint32_t ms) {
    pump_events();
    CPOS_PumpAudio();

    if (ms > 0) {
        usleep(static_cast<useconds_t>(ms) * 1000u);
    } else {
        cpos::sys::yield();
    }
}

extern "C" uint32_t DG_GetTicksMs() {
    return static_cast<uint32_t>(cpos::sys::uptime_ms());
}

extern "C" int DG_GetKey(int* pressed, unsigned char* doomKey) {
    pump_events();
    if (g_kq_head == g_kq_tail) return 0;

    KeyItem item = g_key_queue[g_kq_head];
    g_kq_head = (g_kq_head + 1) % KEY_QUEUE_CAP;
    *pressed = item.pressed;
    *doomKey = item.key;
    return 1;
}

extern "C" void DG_SetWindowTitle(const char* title) {
    if (title) std::printf("DOOM: %s\n", title);
}

int main() {
    // Auto-create Doom's config directory on FAT32 and point -iwad to 2:/doom1.wad
    cpos::sys::mkdir("2:/doom");

    static char arg0[] = "doom.elf";
    static char arg1[] = "-iwad";
    static char arg2[] = "2:/doom1.wad";
    static char arg3[] = "-config";
    static char arg4[] = "2:/doom/default.cfg";
    static char* argv[] = { arg0, arg1, arg2, arg3, arg4, nullptr };

    std::printf("Starting DOOM on ComputiOS...\n");
    doomgeneric_Create(5, argv);

    for (;;) {
        doomgeneric_Tick();
    }
    return 0;
}