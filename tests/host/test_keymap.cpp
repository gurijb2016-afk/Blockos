#include "keymap.hpp"
#include <stdio.h>
static int fails = 0, checks = 0;
#define CHECK(c) do { ++checks; if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

static KeyEvent ev(uint8_t sc, bool pressed, bool ext = false) {
    KeyEvent e{}; e.scancode = sc; e.is_pressed = pressed; e.is_extended = ext; return e;
}
// press a key, return the emitted char (press only; releases emit nothing)
static char press(Keymap& k, uint8_t sc) { return k.translate(ev(sc, true)).ch; }
static void shift(Keymap& k, bool on) { k.translate(ev(0x2A, on)); }

int main() {
    // --- US layout unchanged (default off) ---
    {
        Keymap k;
        CHECK(!k.hungarian());
        CHECK(press(k, 0x15) == 'y');
        CHECK(press(k, 0x2C) == 'z');
        CHECK(press(k, 0x1E) == 'a');
        shift(k, true); CHECK(press(k, 0x02) == '!'); shift(k, false);
    }
    // --- Hungarian layout ---
    {
        Keymap k; k.set_hungarian(true);
        CHECK(press(k, 0x15) == 'z');                       // QWERTZ: z on the y key
        CHECK(press(k, 0x2C) == 'y');
        CHECK(press(k, 0x1E) == 'a');                       // unchanged letters
        CHECK(press(k, 0x0B) == (char)0xF6);                // o-umlaut
        CHECK(press(k, 0x1A) == (char)0xF5);                // o-double-acute
        CHECK(press(k, 0x1B) == (char)0xFA);                // u-acute
        CHECK(press(k, 0x27) == (char)0xE9);                // e-acute
        CHECK(press(k, 0x28) == (char)0xE1);                // a-acute
        CHECK(press(k, 0x2B) == (char)0xFB);                // u-double-acute
        CHECK(press(k, 0x56) == (char)0xED);                // i-acute
        CHECK(press(k, 0x29) == '0');
        shift(k, true);
        CHECK(press(k, 0x02) == '\'');                      // shifted 1
        CHECK(press(k, 0x03) == '"');                       // shifted 2
        CHECK(press(k, 0x0B) == (char)0xD6);                // O-umlaut
        CHECK(press(k, 0x1A) == (char)0xD5);                // O-double-acute
        CHECK(press(k, 0x15) == 'Z');                       // shifted z
        CHECK(press(k, 0x1E) == 'A');                       // shifted a
        CHECK(press(k, 0x27) == (char)0xC9);                // E-acute
        CHECK(press(k, 0x56) == (char)0xCD);                // I-acute
        shift(k, false);
        // caps lock on a Hungarian letter key: y/z position still follows the layout
        k.translate(ev(0x3A, true)); k.translate(ev(0x3A, false));
        CHECK(press(k, 0x15) == 'Z');
    }
    printf("%d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
