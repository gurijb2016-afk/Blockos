#pragma once
#include <cstdint>

#include "ps2keyboard.hpp"

enum class NonCharacterKey : uint8_t
{
    None = 0,
    Backspace,
    Enter,
    Escape,
    Tab,
    Delete,
    Up,
    Down,
    Left,
    Right,
    Home,
    End,
    PageUp,
    PageDown,
};

struct KeyPress
{
    char ch; // 0 when this key produces no character
    NonCharacterKey key; // NonCharacterKey::None when this key produces a character
};


// Scancode to character tables, indexed by the set-1 make code.
// PS2Keyboard::poll() masks the scancode with 0x7F, so the index is always in the range 0-127.
static constexpr char scan_base[128] = {
    /* 0x00 */ 0,
    0,
    '1',
    '2',
    '3',
    '4',
    '5',
    '6',
    /* 0x08 */ '7',
    '8',
    '9',
    '0',
    '-',
    '=',
    0,
    0,
    /* 0x10 */ 'q',
    'w',
    'e',
    'r',
    't',
    'y',
    'u',
    'i',
    /* 0x18 */ 'o',
    'p',
    '[',
    ']',
    0,
    0,
    'a',
    's',
    /* 0x20 */ 'd',
    'f',
    'g',
    'h',
    'j',
    'k',
    'l',
    ';',
    /* 0x28 */ '\'',
    '`',
    0,
    '\\',
    'z',
    'x',
    'c',
    'v',
    /* 0x30 */ 'b',
    'n',
    'm',
    ',',
    '.',
    '/',
    0,
    0,
    /* 0x38 */ 0,
    ' ',
    0,
    0,
    0,
    0,
    0,
    0,
};

static constexpr char scan_shift[128] = {
    /* 0x00 */ 0,
    0,
    '!',
    '@',
    '#',
    '$',
    '%',
    '^',
    /* 0x08 */ '&',
    '*',
    '(',
    ')',
    '_',
    '+',
    0,
    0,
    /* 0x10 */ 'Q',
    'W',
    'E',
    'R',
    'T',
    'Y',
    'U',
    'I',
    /* 0x18 */ 'O',
    'P',
    '{',
    '}',
    0,
    0,
    'A',
    'S',
    /* 0x20 */ 'D',
    'F',
    'G',
    'H',
    'J',
    'K',
    'L',
    ':',
    /* 0x28 */ '"',
    '~',
    0,
    '|',
    'Z',
    'X',
    'C',
    'V',
    /* 0x30 */ 'B',
    'N',
    'M',
    '<',
    '>',
    '?',
    0,
    0,
    /* 0x38 */ 0,
    ' ',
    0,
    0,
    0,
    0,
    0,
    0,
};

// guard against an off-by-one error
static_assert(scan_base[0x02] == '1', "digit row shifted");
static_assert(scan_base[0x11] == 'w', "qwerty row shifted");
static_assert(scan_base[0x1E] == 'a', "home row shifted");
static_assert(scan_base[0x2C] == 'z', "bottom row shifted");
static_assert(scan_base[0x35] == '/', "punctuation shifted");
static_assert(scan_base[0x39] == ' ', "space shifted");

static_assert(scan_shift[0x02] == '!', "shifted digit row shifted");
static_assert(scan_shift[0x11] == 'W', "shifted qwerty row shifted");
static_assert(scan_shift[0x1E] == 'A', "shifted home row shifted");
static_assert(scan_shift[0x2C] == 'Z', "shifted bottom row shifted");
static_assert(scan_shift[0x35] == '?', "shifted punctuation shifted");

// Hungarian (QWERTZ) layout: overrides on top of the US tables above.
// Non-ASCII characters are single ISO-8859-2 bytes (the terminal font is Latin-2).
// UNVERIFIED against a physical Hungarian keyboard: transcribed from the standard layout.
struct HuKey
{
    uint8_t sc;
    char base;
    char shift;
};

static constexpr HuKey kHuKeys[] = {
    {0x29, '0', static_cast<char>(0xA7)},           // grave: 0 / section sign
    {0x02, '1', '\''},
    {0x03, '2', '"'},
    {0x04, '3', '+'},
    {0x05, '4', '!'},
    {0x06, '5', '%'},
    {0x07, '6', '/'},
    {0x08, '7', '='},
    {0x09, '8', '('},
    {0x0A, '9', ')'},
    {0x0B, static_cast<char>(0xF6), static_cast<char>(0xD6)}, // o-umlaut
    {0x0C, static_cast<char>(0xFC), static_cast<char>(0xDC)}, // u-umlaut
    {0x0D, static_cast<char>(0xF3), static_cast<char>(0xD3)}, // o-acute
    {0x15, 'z', 'Z'},                                          // QWERTZ: z here, y moved
    {0x1A, static_cast<char>(0xF5), static_cast<char>(0xD5)}, // o-double-acute
    {0x1B, static_cast<char>(0xFA), static_cast<char>(0xDA)}, // u-acute
    {0x27, static_cast<char>(0xE9), static_cast<char>(0xC9)}, // e-acute
    {0x28, static_cast<char>(0xE1), static_cast<char>(0xC1)}, // a-acute
    {0x2B, static_cast<char>(0xFB), static_cast<char>(0xDB)}, // u-double-acute
    {0x2C, 'y', 'Y'},
    {0x33, ',', '?'},
    {0x34, '.', ':'},
    {0x35, '-', '_'},
    {0x56, static_cast<char>(0xED), static_cast<char>(0xCD)}, // i-acute (extra key)
};

class Keymap
{
   public:
    Keymap() = default;

    KeyPress translate(const KeyEvent& event)
    {
        KeyPress key_press{};

        switch (event.scancode)
        {
            case 0x1D: // Ctrl
                ctrl_pressed_ = event.is_pressed;
                return key_press;
            case 0x2A: // Left Shift
            case 0x36: // Right Shift
                // guard is needed to protect against fake shifts injected by some extended keys when Numlock is on
                if (!event.is_extended) shift_pressed_ = event.is_pressed;
                return key_press;
            case 0x38: // Alt
                alt_pressed_ = event.is_pressed;
                return key_press;
            case 0x3A: // Caps Lock
                if (event.is_pressed)
                {
                    caps_lock_ = !caps_lock_;
                    caps_held = true;
                }
                else
                {
                    caps_held = false;
                }
                return key_press;
        }

        if (!event.is_pressed) return key_press; // don't emit non-modifier keys on release

        if (event.is_extended)
        {
            switch (event.scancode)
            {
                case 0x48:
                    key_press.key = NonCharacterKey::Up;
                    break;
                case 0x50:
                    key_press.key = NonCharacterKey::Down;
                    break;
                case 0x4B:
                    key_press.key = NonCharacterKey::Left;
                    break;
                case 0x4D:
                    key_press.key = NonCharacterKey::Right;
                    break;
                case 0x47:
                    key_press.key = NonCharacterKey::Home;
                    break;
                case 0x4F:
                    key_press.key = NonCharacterKey::End;
                    break;
                case 0x49:
                    key_press.key = NonCharacterKey::PageUp;
                    break;
                case 0x51:
                    key_press.key = NonCharacterKey::PageDown;
                    break;
                case 0x53:
                    key_press.key = NonCharacterKey::Delete;
                    break;
                case 0x1C: // keypad Enter
                    key_press.key = NonCharacterKey::Enter;
                    break;
                case 0x35: // keypad /
                    key_press.ch = '/';
                    break;
                default:
                    break;
            }

            return key_press;
        }
        switch (event.scancode)
        {
            case 0x0E: // Backspace
                key_press.key = NonCharacterKey::Backspace;
                return key_press;
            case 0x1C: // Enter
                key_press.key = NonCharacterKey::Enter;
                return key_press;
            case 0x01: // Escape
                key_press.key = NonCharacterKey::Escape;
                return key_press;
            case 0x0F: // Tab
                key_press.key = NonCharacterKey::Tab;
                return key_press;
            case 0x53: // Delete
                key_press.key = NonCharacterKey::Delete;
                return key_press;
        }

        if (event.scancode != 0)
        {
            char base_char = base_of(event.scancode);
            if (base_char == 0)
            {
                return key_press;
            }

            bool is_alpha = (base_char >= 'a' && base_char <= 'z');

            if (is_alpha && (caps_lock_ ^ caps_held ^ shift_pressed_))
            {
                key_press.ch = shift_of(event.scancode);
            }
            else
            {
                key_press.ch = shift_pressed_ ? shift_of(event.scancode) : base_char;
            }

            key_press.key = NonCharacterKey::None;
        }

        return key_press;
    }

    void set_hungarian(bool on) { hungarian_ = on; }
    bool hungarian() const { return hungarian_; }

   private:
    char base_of(uint8_t sc) const
    {
        if (hungarian_)
            for (const HuKey& k : kHuKeys)
                if (k.sc == sc) return k.base;
        return scan_base[sc];
    }
    char shift_of(uint8_t sc) const
    {
        if (hungarian_)
            for (const HuKey& k : kHuKeys)
                if (k.sc == sc) return k.shift;
        return scan_shift[sc];
    }

    bool hungarian_ = false;
    bool shift_pressed_ = false;
    bool ctrl_pressed_ = false;
    bool alt_pressed_ = false;
    bool caps_lock_ = false;
    bool caps_held = false;
};
