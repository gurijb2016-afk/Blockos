#include "progress_watch.hpp"
#include "pe_loader.hpp"
#include "drivers/hardware_autoprobe.hpp"
#include "allocator.hpp"
extern uint64_t g_pml4_skips;
extern uint64_t g_alias_hits;
extern uint64_t g_reaps;
extern uint64_t g_alias_pids;
extern uint64_t g_alias_first_pa;
extern uint64_t g_alias_first_va;
#include "arch/86_64x/hardware_tables.hpp"
#include "backbuffer.h"
#include "cmd/cmd_forth.hpp"
#include "cmd/command.hpp"
#include "console.hpp"
#include "drivers/keymap.hpp"
#include "drivers/ata_devices.hpp"
#include "drivers/acpi.hpp"
#include "drivers/pci.hpp"
#include "drivers/pci_subsystem.hpp"
#include "events.hpp"
#include "font8x8.h"
#include "fs/fat32.hpp"
#include "proc.hpp"
#include "shell.hpp"
#include "sysmem.hpp"
#include "vfs.hpp"
#include "paging.hpp"
#include "process.hpp"
#include "virtio_input.hpp"
#include "input_bridge.hpp"
#include "drivers/dhcp_dns_stack.hpp"
#include "drivers/virtio_blk.hpp"
#include "drivers/nvme.hpp"
#include "drivers/ahci.hpp"
#include "drivers/audio.hpp"
#include "drivers/power.hpp"
#include "drivers/serial.hpp"
#include "fs/vfs_blk_adapter.hpp"
#include "net/net.hpp"
#include "drivers/uefi_smp.hpp"

extern "C"
{
#include <efi.h>
}

extern "C" volatile uint64_t blockos_fault_vector;
extern "C" volatile uint64_t blockos_fault_seen;
extern "C" volatile uint64_t blockos_fault_error;
extern "C" volatile uint64_t blockos_fault_rip;
extern "C" volatile uint64_t blockos_fault_cr2;
extern "C" volatile uint64_t blockos_fault_bt[12];
extern "C" volatile uint64_t blockos_fault_bt_count;
extern "C" volatile uint64_t blockos_fault_proc[5];
extern "C" volatile uint64_t blockos_fault_proc_valid;
extern "C" bool blockos_space_init(EFI_SYSTEM_TABLE*);
extern "C" bool blockos_storage_init();
extern "C" bool blockos_space_recovery_requested();
extern "C"
{
#include <efilib.h>
}

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static inline void early_serial_out(char c)
{
    uint16_t port = 0x3F8;
    asm volatile("outb %0, %1" : : "a"(c), "Nd"(port));
}

static void early_serial_str(const char* s)
{
    while (*s) early_serial_out(*s++);
}

__attribute__((constructor(101)))
static void boot_marker_a(void) { early_serial_str("A"); }

__attribute__((constructor(200)))
static void boot_marker_b(void) { early_serial_str("B"); }

__attribute__((constructor(65000)))
static void boot_marker_c(void) { early_serial_str("C\n"); }

struct Window
{
    int x;
    int y;
    int w;
    int h;

    bool dragging;
    int drag_offset_x;
    int drag_offset_y;
};


/*
 * ============================================================
 * Draw file content
 * ============================================================
 */
static void draw_file_content(
    uint8_t* buffer,
    uint32_t width,
    const char* filename,
    int x,
    int y,
    int w,
    int h)
{
    bb_draw_rect(
        buffer,
        width,
        x,
        y,
        w,
        h,
        0x00FFFFFF);

    uint32_t size = 0;

    const uint8_t* data =
        vfs::read_file(filename, &size);

    if (!data)
        return;

    int tx = x + 4;
    int ty = y + 4;

    int cols = (w - 8) / 8;

    if (cols <= 0)
        return;

    int cx = 0;

    for (uint32_t i = 0; i < size; ++i)
    {
        char c = (char) data[i];

        if (c == '\n' || cx >= cols)
        {
            cx = 0;
            ty += 10;

            if (c == '\n')
                continue;
        }

        if (ty >= y + h - 8)
            break;

        bb_draw_char(
            buffer,
            width,
            tx + cx * 8,
            ty,
            c,
            0x00000000);

        ++cx;
    }
}


/*
 * ============================================================
 * Draw file list
 * ============================================================
 */
static void draw_file_list(
    uint8_t* buffer,
    uint32_t width,
    const Window& win)
{
    int x = win.x + 4;
    int y = win.y + 28;

    int w = win.w - 8;
    int h = win.h - 36;

    bb_draw_rect(
        buffer,
        width,
        x,
        y,
        w,
        h,
        0x00FFFFFF);

    int tx = win.x + 8;
    int ty = win.y + 32;

    size_t count =
        vfs::count_files();

    for (size_t i = 0; i < count; ++i)
    {
        const char* name =
            vfs::name_at(i);

        if (!name)
            continue;

        int line_y =
            ty + (int) i * 10;

        if (line_y >= win.y + win.h - 8)
            break;

        bb_draw_text(
            buffer,
            width,
            tx,
            line_y,
            name,
            0x00000000);
    }
}


/*
 * ============================================================
 * Draw main window
 * ============================================================
 */
static void draw_main_window(
    uint8_t* buffer,
    uint32_t width,
    const Window& win)
{
    /*
     * Window
     */
    bb_draw_rect(
        buffer,
        width,
        win.x,
        win.y,
        win.w,
        win.h,
        0x00C0C0C0);

    /*
     * Title bar
     */
    bb_draw_rect(
        buffer,
        width,
        win.x,
        win.y,
        win.w,
        24,
        0x00008080);

    /*
     * Title
     */
    bb_draw_text(
        buffer,
        width,
        win.x + 8,
        win.y + 6,
        "BlockOS",
        0x00FFFFFF);

    /*
     * Content
     */
    draw_file_content(
        buffer,
        width,
        "readme.txt",
        win.x + 4,
        win.y + 28,
        win.w - 8,
        win.h - 36);
}


/*
 * ============================================================
 * Draw editor
 * ============================================================
 */
static void draw_editor(
    uint8_t* buffer,
    uint32_t width,
    const Window& win,
    const char* filename,
    const char* text,
    size_t length)
{
    /*
     * Window
     */
    bb_draw_rect(
        buffer,
        width,
        win.x,
        win.y,
        win.w,
        win.h,
        0x00E0E0E0);

    /*
     * Title
     */
    bb_draw_rect(
        buffer,
        width,
        win.x,
        win.y,
        win.w,
        24,
        0x00006060);

    if (filename)
    {
        bb_draw_text(
            buffer,
            width,
            win.x + 8,
            win.y + 6,
            filename,
            0x00FFFFFF);
    }

    /*
     * Editor area
     */
    int area_x = win.x + 4;
    int area_y = win.y + 28;
    int area_w = win.w - 8;
    int area_h = win.h - 36;

    bb_draw_rect(
        buffer,
        width,
        area_x,
        area_y,
        area_w,
        area_h,
        0x00FFFFFF);

    int tx = win.x + 8;
    int ty = win.y + 32;

    int cols = (win.w - 16) / 8;

    if (cols <= 0)
        return;

    int cx = 0;

    for (size_t i = 0; i < length; ++i)
    {
        char c = text[i];

        if (c == '\n' || cx >= cols)
        {
            cx = 0;
            ty += 10;

            if (c == '\n')
                continue;
        }

        if (ty >= win.y + win.h - 8)
            break;

        bb_draw_char(
            buffer,
            width,
            tx + cx * 8,
            ty,
            c,
            0x00000000);

        ++cx;
    }
}

static void survey_memory_map(
    const void* map,
    UINTN map_size,
    UINTN desc_size,
    sysmem::SystemMemoryRecord& out)
{
    out = sysmem::SystemMemoryRecord{};

    const uint8_t* p = (const uint8_t*) map;
    const uint8_t* end = p + map_size;

    for (; p + desc_size <= end; p += desc_size)
    {
        const EFI_MEMORY_DESCRIPTOR* d =
            (const EFI_MEMORY_DESCRIPTOR*) p;

        const uint64_t bytes =
            (uint64_t) d->NumberOfPages * 4096ull;

        out.regions++;

        switch (d->Type)
        {
            case EfiConventionalMemory:
                out.free += bytes;

                if (bytes > out.largest_free)
                    out.largest_free = bytes;

                break;

            case EfiBootServicesCode:
            case EfiBootServicesData:
                out.reclaimable += bytes;
                break;

            case EfiLoaderCode:
            case EfiLoaderData:
                out.kernel += bytes;
                break;

            case EfiRuntimeServicesCode:
            case EfiRuntimeServicesData:
            case EfiACPIReclaimMemory:
            case EfiACPIMemoryNVS:
                out.firmware += bytes;
                break;

            default:
                continue;
        }

        out.total += bytes;

        const uint64_t top =
            (uint64_t) d->PhysicalStart + bytes;

        if (top > out.highest_addr)
            out.highest_addr = top;
    }
}

/*
 * ============================================================
 * Console output sink
 * ============================================================
 */

extern "C" void blockos_tty_init();

extern "C" void blockos_tty_set_output_callback(
    void (*callback)(const char* data, size_t length, void* user),
    void* user);

extern "C" void blockos_tty_input_char(uint8_t c);
extern "C" void blockos_tty_input_bytes(const void* data, size_t length);

static Framebuffer* g_flush_fb = nullptr;
static void* g_flush_backbuf = nullptr;

static void flush_console();

static Console* g_console_sink = nullptr;
static Keymap g_tty_keymap;   /* layout is selected at runtime in efi_main: static ctors do not run here */

static void console_sink(const char* data, size_t length, void*)
{
    if (!g_console_sink || !data)
        return;

    for (size_t i = 0; i < length; ++i)
        g_console_sink->putc(data[i]);

    flush_console();
}

static void tty_send_escape(const char* sequence)
{
    blockos_tty_input_bytes(
        sequence,
        strlen(sequence));
}

static void route_keyboard_event_to_tty(
    const blockos::input::Event& ev)
{
    if (ev.type != blockos::input::EVENT_KEYBOARD)
        return;

    KeyEvent kev{};
    kev.scancode = static_cast<uint8_t>(ev.scancode & 0xFFu);
    kev.is_pressed = ev.pressed != 0;
    kev.is_extended = ev.extended != 0;

    const KeyPress press =
        g_tty_keymap.translate(kev);

    if (!kev.is_pressed)
        return;

    if (press.ch != 0)
    {
        blockos_tty_input_char(
            static_cast<uint8_t>(press.ch));
        return;
    }

    switch (press.key)
    {
        case NonCharacterKey::Backspace:
            blockos_tty_input_char(0x7F);
            break;

        case NonCharacterKey::Enter:
            blockos_tty_input_char('\n');
            break;

        case NonCharacterKey::Tab:
            blockos_tty_input_char('\t');
            break;

        case NonCharacterKey::Escape:
            blockos_tty_input_char(0x1B);
            break;

        case NonCharacterKey::Delete:
            tty_send_escape("\x1b[3~");
            break;

        case NonCharacterKey::Up:
            tty_send_escape("\x1b[A");
            break;

        case NonCharacterKey::Down:
            tty_send_escape("\x1b[B");
            break;

        case NonCharacterKey::Right:
            tty_send_escape("\x1b[C");
            break;

        case NonCharacterKey::Left:
            tty_send_escape("\x1b[D");
            break;

        case NonCharacterKey::Home:
            tty_send_escape("\x1b[H");
            break;

        case NonCharacterKey::End:
            tty_send_escape("\x1b[F");
            break;

        case NonCharacterKey::PageUp:
            tty_send_escape("\x1b[5~");
            break;

        case NonCharacterKey::PageDown:
            tty_send_escape("\x1b[6~");
            break;

        case NonCharacterKey::None:
        default:
            break;
    }
}

static volatile bool g_display_owned = false;
extern "C" void blockos_display_claim(void) { g_display_owned = true; }
/* GOP geometry for the DRM blit (set once the framebuffer is known). */
static uint32_t g_gop_width = 0, g_gop_height = 0, g_gop_stride_px = 0;
extern "C" void blockos_gop_geometry(uint32_t* w, uint32_t* h, uint32_t* stride_px)
{
    if (w) *w = g_gop_width;
    if (h) *h = g_gop_height;
    if (stride_px) *stride_px = g_gop_stride_px;
}
extern "C" void blockos_display_release(void) { g_display_owned = false; }

static void service_tty_input()
{
    blockos::input::poll_hardware();

    // When a userspace X11 display server owns /devices/display, leave
    // keyboard & mouse events in blockos::input for /devices/x11-input!
    if (g_display_owned)
        return;

    blockos::input::Event events[32]{};

    for (;;)
    {
        const size_t n =
            blockos::input::read(
                events,
                sizeof(events) / sizeof(events[0]));

        if (n == 0)
            break;

        for (size_t i = 0; i < n; ++i)
            route_keyboard_event_to_tty(events[i]);
    }

    // Also accept interactive input from 16550 serial console (COM1).
    for (int i = 0; i < 64; ++i)
    {
        const int16_t ch = serial::read_char_nonblocking();
        if (ch < 0)
            break;
        uint8_t c = static_cast<uint8_t>(ch);
        if (c == '\r') c = '\n';
        blockos_tty_input_char(c);
    }
}

extern "C" void blockos_kernel_poll_input()
{
    service_tty_input();
}

static void stdio_sink(const char* data, size_t length)
{
    console_sink(data, length, nullptr);
}

/*
 * ============================================================
 * Block devices
 * ============================================================
 */

static AtaPio g_ata_boot;
static AtaPio g_ata_data;
static AtaPio g_ata_fs;

AtaPio& ata_boot_disk()
{
    return g_ata_boot;
}

AtaPio& ata_data_disk()
{
    return g_ata_data;
}

AtaPio& ata_fs_disk()
{
    return g_ata_fs;
}

/* Set once a userspace process maps /devices/display: the console must not
 * repaint the framebuffer over the X server's pixels. Cleared on panic/fault. */

static void flush_console()
{
    if (g_display_owned || !g_console_sink || !g_flush_fb || !g_flush_backbuf)
        return;

    g_console_sink->render(
        (uint8_t*) g_flush_backbuf,
        g_flush_fb->Width);

    int dy = g_console_sink->y();
    int dh = g_console_sink->h();
    (void)g_console_sink->dirty_band(&dy, &dh);

    bb_blit_region_to_fb(
        g_flush_fb,
        (const uint8_t*) g_flush_backbuf,
        g_console_sink->x(),
        dy,
        g_console_sink->w(),
        dh);

    g_console_sink->clear_dirty_band();
}

extern "C" void blockos_panic_flush(void)
{
    g_display_owned = false;
    flush_console();
}

/* Show a useful diagnostic instead of silently halting on a black screen. */
static void boot_error_halt(Console& console, const char* reason)
{
    console.clear();
    console.print("BlockOS boot error:");
    console.newline();
    console.print(reason);
    console.newline();
    flush_console();

    /* Keep a second copy for QEMU's serial log/debug console. */
    early_serial_str("BlockOS boot error: ");
    early_serial_str(reason);
    early_serial_out('\n');

    while (1)
    {
        __asm__ volatile("cli; hlt");
    }
}

__attribute__((unused)) static void trace(Console& out, const char* message)
{
    out.print(message);
    out.newline();

    flush_console();
}

static void init_block_devices(Console& out)
{
    const bool modern_storage =
        virtio_blk::is_ready() || nvme::available() || ahci::available();

    if (!g_ata_boot.init(AtaPio::Bus::Primary, AtaPio::Drive::Master) && !modern_storage)
    {
        out.print("ata0: ");
        out.print(AtaPio::error_name(g_ata_boot.error_at(0)));
        out.newline();
    }

    if (!g_ata_data.init(AtaPio::Bus::Primary, AtaPio::Drive::Slave) && !modern_storage)
    {
        out.print("ata1: ");
        out.print(AtaPio::error_name(g_ata_data.error_at(0)));
        out.newline();
    }

    if (!g_ata_fs.init(AtaPio::Bus::Secondary, AtaPio::Drive::Master) && !modern_storage)
    {
        out.print("ata2: ");
        out.print(AtaPio::error_name(g_ata_fs.error_at(0)));
        out.newline();
    }

    if (g_ata_fs.present())
    {
        legacy_fat32_fs.attach(g_ata_fs);
        legacy_fat32_fs.initialize();
    }
}

/*
 * ============================================================
 * Command dispatch
 * ============================================================
 */

static void run_command(const Args& args, Console& out)
{
    if (blockos::cmd::forth_main(args))
        return;

    if (args.count == 0)
        return;

    const char* name = args.argv[0];

    int status = 0;

    if (blockos::cmd::run_registered(args, out, &status))
        return;

    char output[1024];

    const size_t written =
        blockos::proc::read(
            name,
            output,
            sizeof(output));

    if (written > 0)
    {
        out.print(output);
        return;
    }

    char path[128];
    size_t n = 0;

    path[n++] = '/';
    path[n++] = 'b';
    path[n++] = 'i';
    path[n++] = 'n';
    path[n++] = '/';

    for (size_t i = 0; name[i] && n + 1 < sizeof(path); ++i)
        path[n++] = name[i];

    path[n] = '\0';

    uint32_t elf_size = 0;

    const uint8_t* elf =
        vfs::read_file(
            path,
            &elf_size);

    if (elf)
    {
        process::Process* p =
            process::create(
                elf,
                elf_size);

        if (!p)
        {
            out.print("exec: ELF load failed");
            out.newline();
            return;
        }

        process::run(p);
        return;
    }

    out.print("unknown command: ");
    out.print(name);
    out.newline();
}

/*
 * ============================================================
 * Splash screen
 * ============================================================
 */

static size_t text_length(const char* s)
{
    size_t n = 0;

    while (s[n] != '\0')
        ++n;

    return n;
}

static void draw_centered(
    uint8_t* buffer,
    uint32_t width,
    int area_x,
    int area_w,
    int y,
    const char* text,
    uint32_t color)
{
    const int text_w =
        (int) (text_length(text) * 8);

    if (text_w > area_w)
        return;

    bb_draw_text(
        buffer,
        width,
        (uint32_t) (area_x + (area_w - text_w) / 2),
        (uint32_t) y,
        text,
        color);
}

static void draw_block_art(
    uint8_t* buffer,
    uint32_t width,
    int x,
    int y,
    const char* const* rows,
    int row_count,
    int line_h,
    uint32_t color)
{
    for (int i = 0; i < row_count; ++i)
    {
        bb_draw_text(
            buffer,
            width,
            (uint32_t) x,
            (uint32_t) (y + i * line_h),
            rows[i],
            color);
    }
}

static void draw_splash(
    uint8_t* buffer,
    uint32_t width,
    uint32_t height)
{
    const int w = (int) width;
    const int h = (int) height;

    bb_clear(
        buffer,
        width,
        height,
        0x00101820);

    // clang-format off
    const char* banner[5] = {
    "    _|_|_|    _|                      _|          _|_|      _|_|_|",
    "    _|    _|  _|    _|_|      _|_|_|  _|  _|    _|    _|  _|",
    "    _|_|_|    _|  _|    _|  _|        _|_|      _|    _|    _|_|",
    "    _|    _|  _|  _|    _|  _|        _|  _|    _|    _|        _|",
    "    _|_|_|    _|    _|_|      _|_|_|  _|    _|    _|_|    _|_|_|"
    };
    // clang-format on

    const char* saturn[36] = {
        "                                                                  ..;===+.",
        "                                                              .:=iiiiii=+=",
        "                                                           .=i))=;::+)i=+,",
        "                                                        ,=i);)I)))I):=i=;",
        "                                                     .=i==))))ii)))I:i++",
        "                                                   +)+))iiiiiiii))I=i+:'",
        "                              .,:;;++++++;:,.       )iii+:::;iii))+i='",
        "                           .:;++=iiiiiiiiii=++;.    =::,,,:::=i));=+'",
        "                         ,;+==ii)))))))))))ii==+;,      ,,,:=i))+=:",
        "                       ,;+=ii))))))IIIIII))))ii===;.    ,,:=i)=i+",
        "                      ;+=ii)))IIIIITIIIIII))))iiii=+,   ,:=));=,",
        "                    ,+=i))IIIIIITTTTTITIIIIII)))I)i=+,,:+i)=i+",
        "                   ,+i))IIIIIITTTTTTTTTTTTI))IIII))i=::i))i='",
        "                  ,=i))IIIIITLLTTTTTTTTTTIITTTTIII)+;+i)+i`",
        "                  =i))IIITTLTLTTTTTTTTTIITTLLTTTII+:i)ii:'",
        "                 +i))IITTTLLLTTTTTTTTTTTTLLLTTTT+:i)))=,",
        "                 =))ITTTTTTTTTTTLTTTTTTLLLLLLTi:=)IIiii;",
        "                .i)IIITTTTTTTTLTTTITLLLLLLLT);=)I)))))i;",
        "                :))IIITTTTTLTTTTTTLLHLLLLL);=)II)IIIIi=:",
        "                :i)IIITTTTTTTTTLLLHLLHLL)+=)II)ITTTI)i=",
        "                .i)IIITTTTITTLLLHHLLLL);=)II)ITTTTII)i+",
        "                =i)IIIIIITTLLLLLLHLL=:i)II)TTTTTTIII)i'",
        "              +i)i)))IITTLLLLLLLLT=:i)II)TTTTLTTIII)i;",
        "            +ii)i:)IITTLLTLLLLT=;+i)I)ITTTTLTTTII))i;",
        "           =;)i=:,=)ITTTTLTTI=:i))I)TTTLLLTTTTTII)i;",
        "         +i)ii::,  +)IIITI+:+i)I))TTTTLLTTTTTII))=,",
        "       :=;)i=:,,    ,i++::i))I)ITTTTTTTTTTIIII)=+'",
        "     .+ii)i=::,,   ,,::=i)))iIITTTTTTTTIIIII)=+",
        "    ,==)ii=;:,,,,:::=ii)i)iIIIITIIITIIII))i+:'",
        "   +=:))i==;:::;=iii)+)=  `:i)))IIIII)ii+'",
        " .+=:))iiiiiiii)))+ii;",
        ".+=;))iiiiii)));ii+",
        ".+=i:)))))))=+ii+",
        ".;==i+::::=)i=;",
        ",+==iiiiii+,",
        "`+=+++;`",
    };

    const int line_h = 10;

    const int title_x = w / 16;
    const int title_y = h / 10;
    const int title_w = 34 * 8;

    if (title_x + title_w <= w)
    {
        draw_block_art(
            buffer,
            width,
            title_x,
            title_y,
            banner,
            5,
            line_h,
            0x0000C0C0);

        bb_draw_text(
            buffer,
            width,
            (uint32_t) title_x,
            (uint32_t) (title_y + 6 * line_h),
            "x86-64 UEFI",
            0x00808080);
    }

    const int art_w = 76 * 8;
    const int art_h = 36 * 8;
    const int art_x = w - art_w - 32;
    const int art_y = (h - art_h) / 2;

    if (art_x > title_x + title_w + 16 &&
        art_y >= 0 &&
        art_y + art_h <= h)
    {
        draw_block_art(
            buffer,
            width,
            art_x,
            art_y,
            saturn,
            36,
            8,
            0x00C02828);
    }

    draw_centered(
        buffer,
        width,
        0,
        w,
        h - 48,
        "press any key to continue",
        0x00FFFFFF);
}


/*
 * ============================================================
 * PCIe ECAM / ACPI MCFG discovery
 * ============================================================
 */

static const acpi::Rsdp* find_uefi_rsdp(EFI_SYSTEM_TABLE* table)
{
    if (!table)
        return nullptr;

    // ACPI 2.0 GUID: 8868E871-E4F1-11D3-BC22-0080C73C8881
    EFI_GUID acpi20 = {
        0x8868e871, 0xe4f1, 0x11d3,
        {0xbc, 0x22, 0x00, 0x80, 0xc7, 0x3c, 0x88, 0x81}
    };

    // ACPI 1.0 GUID: EB9D2D30-2D88-11D3-9A16-0090273FC14D
    EFI_GUID acpi10 = {
        0xeb9d2d30, 0x2d88, 0x11d3,
        {0x9a, 0x16, 0x00, 0x90, 0x27, 0x3f, 0xc1, 0x4d}
    };

    for (UINTN i = 0; i < table->NumberOfTableEntries; ++i)
    {
        EFI_CONFIGURATION_TABLE& entry = table->ConfigurationTable[i];

        if (CompareGuid(&entry.VendorGuid, &acpi20) ||
            CompareGuid(&entry.VendorGuid, &acpi10))
        {
            return reinterpret_cast<const acpi::Rsdp*>(entry.VendorTable);
        }
    }

    return nullptr;
}

static void configure_pci_ecam(EFI_SYSTEM_TABLE* table)
{
    const acpi::Rsdp* rsdp = find_uefi_rsdp(table);
    if (!rsdp)
        return;

    uint64_t ecam = 0;
    uint16_t segment = 0;
    uint8_t start_bus = 0;
    uint8_t end_bus = 0;

    if (acpi::parse_mcfg(
            rsdp,
            &ecam,
            &segment,
            &start_bus,
            &end_bus))
    {
        if (segment == 0 && ecam != 0 && end_bus >= start_bus)
            pci_set_ecam(ecam, start_bus, end_bus);
    }
}

/*
 * ============================================================
 * EFI entry point
 * ============================================================
 */

/* crt0-efi-x86_64 calls efi_main with the System V ABI (rdi/rsi), so this must
 * NOT be ms_abi (EFIAPI) even though GNU_EFI_USE_MS_ABI is defined. */
extern "C" int linuxkpi_selftest(void);

extern "C" EFI_STATUS efi_main(
    EFI_HANDLE ImageHandle,
    EFI_SYSTEM_TABLE* SystemTable)
{
    InitializeLib(
        ImageHandle,
        SystemTable);

    /*
     * ========================================================
     * GOP
     * ========================================================
     */

    EFI_GRAPHICS_OUTPUT_PROTOCOL* gop = NULL;

    EFI_GUID gopGuid =
        EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;

    EFI_STATUS status =
        (EFI_STATUS) uefi_call_wrapper(
            (void*) BS->LocateProtocol,
            3,
            &gopGuid,
            NULL,
            (void**) &gop);

#ifndef BLOCKOS_SERVER_MODE
    if (EFI_ERROR(status) || gop == NULL)
    {
        Print((CHAR16*) L"Couldn't locate GOP\n");
        return EFI_ABORTED;
    }
#endif

    const bool have_gop = !EFI_ERROR(status) && gop != NULL;

    /*
     * ========================================================
     * Framebuffer
     * ========================================================
     */

    Framebuffer fb{};

    if (have_gop)
    {
        fb.Base =
            (uint8_t*) (UINTN)
                gop->Mode->FrameBufferBase;

        fb.Width =
            gop->Mode->Info->HorizontalResolution;

        fb.Height =
            gop->Mode->Info->VerticalResolution;

        fb.PixelsPerScanLine =
            gop->Mode->Info->PixelsPerScanLine;

        fb.PixelsPerPixel = 4;
    }

    /*
     * ========================================================
     * Backbuffer
     * ========================================================
     */

    UINTN backbuffer_size = have_gop
        ? (UINTN) fb.Width * (UINTN) fb.Height * 4
        : 0;

    /*
     * ========================================================
     * Memory map
     * ========================================================
     */

    UINTN mapSize = 0;
    UINTN mapKey = 0;
    UINTN descSize = 0;
    UINT32 descVersion = 0;

    status =
        (EFI_STATUS) uefi_call_wrapper(
            (void*) BS->GetMemoryMap,
            5,
            &mapSize,
            NULL,
            &mapKey,
            &descSize,
            &descVersion);

    if (status != EFI_BUFFER_TOO_SMALL)
    {
        Print(
            (CHAR16*) L"Unexpected GetMemoryMap status: %r\n");

        return EFI_ABORTED;
    }

    /*
     * Leave extra space.
     */
    mapSize += descSize * 20;

    /*
     * ========================================================
     * Allocate memory map
     * ========================================================
     */

    void* memMap = NULL;

    status =
        (EFI_STATUS) uefi_call_wrapper(
            (void*) BS->AllocatePool,
            3,
            EfiLoaderData,
            mapSize,
            &memMap);

    if (EFI_ERROR(status))
    {
        Print(
            (CHAR16*) L"AllocatePool failed for memMap: %r\n");

        return EFI_ABORTED;
    }

    /*
     * ========================================================
     * Allocate backbuffer
     * ========================================================
     */

    void* backbuf = NULL;

    if (backbuffer_size != 0)
    {
        status =
            (EFI_STATUS) uefi_call_wrapper(
                (void*) BS->AllocatePool,
                3,
                EfiLoaderData,
                backbuffer_size,
                &backbuf);

        if (EFI_ERROR(status))
        {
            Print((CHAR16*) L"AllocatePool failed for backbuffer: %r\n");
            return EFI_ABORTED;
        }
    }

    /*
     * ========================================================
     * Kernel heap
     * ========================================================
     */

#ifdef BLOCKOS_SERVER_MODE
    const size_t heap_size = 32 * 1024 * 1024;
#else
    /* 256 MB: execve reads each binary whole into the heap, and the X
     * server, twm and client processes together need more than 32 MB.
     * pkgsrc bootstrap runs hundreds of short-lived execs and exhausted 128 MB. */
    const size_t heap_size = 1024ULL * 1024 * 1024;
#endif

    void* heapbuf = NULL;

    status =
        (EFI_STATUS) uefi_call_wrapper(
            (void*) BS->AllocatePool,
            3,
            EfiLoaderData,
            heap_size,
            &heapbuf);

    if (EFI_ERROR(status))
    {
        Print(
            (CHAR16*) L"AllocatePool failed for heap: %r\n");

        return EFI_ABORTED;
    }

    // Initialize the kernel heap/DMA allocator before probing hardware backends
    // so DMA-backed drivers (VirtIO, HDA, NIC, xHCI) can allocate queues cleanly.
    allocator::init(
        heapbuf,
        heap_size);

    linuxkpi_selftest();

    // Discover PCIe ECAM from ACPI MCFG before leaving firmware services.
    configure_pci_ecam(SystemTable);

    /* Bring up as many compatible hardware backends as possible before
       ExitBootServices(). Every backend is best-effort and may fail safely. */
    blockos_hw::pre_exit_bootstrap();

#ifdef BLOCKOS_SERVER_MODE
    // Start secondary CPUs before the final memory-map query so their
    // firmware allocations are included in the ExitBootServices map key.
    uefi_smp::start_aps(SystemTable);
#endif

    /*
     * ========================================================
     * Get memory map again
     * ========================================================
     */

    status =
        (EFI_STATUS) uefi_call_wrapper(
            (void*) BS->GetMemoryMap,
            5,
            &mapSize,
            (EFI_MEMORY_DESCRIPTOR*)memMap,
            &mapKey,
            &descSize,
            &descVersion);

    if (status == EFI_BUFFER_TOO_SMALL)
    {
        mapSize += descSize * 20;
        status =
            (EFI_STATUS) uefi_call_wrapper(
                (void*) BS->AllocatePool,
                3,
                EfiLoaderData,
                mapSize,
                &memMap);
        if (!EFI_ERROR(status))
        {
            status =
                (EFI_STATUS) uefi_call_wrapper(
                    (void*) BS->GetMemoryMap,
                    5,
                    &mapSize,
                    (EFI_MEMORY_DESCRIPTOR*)memMap,
                    &mapKey,
                    &descSize,
                    &descVersion);
        }
    }

    if (EFI_ERROR(status))
    {
        Print(
            (CHAR16*) L"GetMemoryMap failed: %r\n");

        return EFI_ABORTED;
    }

    /*
     * ========================================================
     * System memory survey
     * ========================================================
     */

    {
        sysmem::SystemMemoryRecord record;

        survey_memory_map(
            memMap,
            mapSize,
            descSize,
            record);

        sysmem::set_record(record);
    }

    /*
     * ========================================================
     * Allocator (already initialized before pre_exit_bootstrap)
     * ========================================================
     */

#ifdef BLOCKOS_SERVER_MODE
    // Initialize hardware while UEFI console/boot services are still live.
    // The allocated DMA queues/buffers are then included in the final memory map.
    const bool server_blk_ready = virtio_blk::init();
    const bool server_nvme_ready = nvme::init();
    const bool server_audio_ready = audio::init();
    const bool server_power_ready = power::init(SystemTable);
    const bool server_net_ready = (blockos::net::init(), blockos::net::is_initialized());
    (void)server_blk_ready;
    (void)server_nvme_ready;
    (void)server_audio_ready;
    (void)server_power_ready;
    (void)server_net_ready;

    /* Register the controller-neutral storage backend after all controllers
       have had a chance to probe, then expose it to VFS. */
    (void)blockos_storage_init();
    (void)vfs_blk_adapter::init_backend();
    blockos_space_init(SystemTable);
#endif

    /*
     * ========================================================
     * Exit Boot Services
     * ========================================================
     */

    /* Highest physical byte the kernel must be able to reach. Taken from the
     * memory map before ExitBootServices (the map is invalid afterwards). */
    uint64_t kernel_max_phys = 0x100000000ULL;
    {
        const uint8_t* mm = (const uint8_t*) memMap;
        for (UINTN off = 0; off + descSize <= mapSize; off += descSize)
        {
            const EFI_MEMORY_DESCRIPTOR* md =
                (const EFI_MEMORY_DESCRIPTOR*) (mm + off);
            /* MMIO windows can sit very high; they are not RAM and must not
             * inflate the identity map. Device MMIO below 4 GB is mapped
             * regardless (see the 4 GB floor above). */
            /* Only memory the kernel can use or reach as RAM. Reserved,
             * unusable, MMIO and persistent ranges can end very high and
             * would make the identity map absurdly large. */
            switch (md->Type)
            {
            case EfiLoaderCode:
            case EfiLoaderData:
            case EfiBootServicesCode:
            case EfiBootServicesData:
            case EfiRuntimeServicesCode:
            case EfiRuntimeServicesData:
            case EfiConventionalMemory:
            case EfiACPIReclaimMemory:
            case EfiACPIMemoryNVS:
                break;
            default:
                continue;
            }
            uint64_t end = md->PhysicalStart + md->NumberOfPages * 4096ULL;
            if (end > kernel_max_phys)
                kernel_max_phys = end;
        }
        for (uint32_t i = 0; i < pci_bus_manager.device_count(); ++i)
        {
            const PciDevice* d = pci_bus_manager.device_at(i);
            if (!d || !d->is_valid) continue;
            for (int b = 0; b < 6; ++b)
            {
                if (d->bar[b] >= 0x100000000ULL)
                {
                    uint64_t bar_end = d->bar[b] + (16ULL << 20);
                    if (bar_end > kernel_max_phys && bar_end <= (64ULL << 30))
                        kernel_max_phys = bar_end;
                }
            }
        }
    }

    if (kernel_max_phys > (64ULL << 30))
        kernel_max_phys = 64ULL << 30;

    status =
        (EFI_STATUS) uefi_call_wrapper(
            (void*) BS->ExitBootServices,
            2,
            ImageHandle,
            mapKey);

    if (EFI_ERROR(status))
    {
        status =
            (EFI_STATUS) uefi_call_wrapper(
                (void*) BS->GetMemoryMap,
                5,
                &mapSize,
                (EFI_MEMORY_DESCRIPTOR*)memMap,
                &mapKey,
                &descSize,
                &descVersion);
        if (!EFI_ERROR(status))
        {
            status =
                (EFI_STATUS) uefi_call_wrapper(
                    (void*) BS->ExitBootServices,
                    2,
                    ImageHandle,
                    mapKey);
        }
    }

    if (EFI_ERROR(status))
    {
        return EFI_ABORTED;
    }

    /* Firmware page tables are read-only in places; switch to our own. */
    if (!paging::install_kernel_identity_map(kernel_max_phys))
    {
        for (;;) { __asm__ volatile("cli; hlt"); }
    }

    // Identity-map any 64-bit PCI MMIO BARs located above 4 GB (e.g. OVMF maps
    // NVMe and xHCI MMIO around 0x80000000000 on q35) so post-ExitBootServices
    // MMIO accesses to NVMe, xHCI, and other 64-bit BARs never page-fault.
    for (uint32_t i = 0; i < pci_bus_manager.device_count(); ++i)
    {
        const PciDevice* d = pci_bus_manager.device_at(i);
        if (!d || !d->is_valid) continue;
        for (int b = 0; b < 6; ++b)
        {
            if (d->bar[b] >= 0x100000000ULL)
                (void)paging::map_mmio_range(d->bar[b], 64 * 1024);
        }
    }

    if (have_gop && fb.Base)
    {
        const size_t fb_bytes =
            static_cast<size_t>(fb.PixelsPerScanLine) *
            static_cast<size_t>(fb.Height) * 4u;
        (void)paging::mark_framebuffer_wc(
            reinterpret_cast<uint64_t>(fb.Base),
            fb_bytes);
    }

    /*
     * ========================================================
     * GDT/IDT
     * ========================================================
     */

    cpu_tables.init();

#ifdef BLOCKOS_SERVER_MODE
    uefi_smp::release_aps();
#endif

    /*
     * ========================================================
     * Input for boot splash only
     * ========================================================
     *
     * The kernel no longer owns a GUI/editor/shell window.
     * The only keyboard handling here is dismissing the boot
     * splash before entering the first userspace program.
     */

    /*
     * ========================================================
     * TTY / userspace runtime
     * ========================================================
     */

    /* Create the framebuffer console before any fatal boot checks below.
     * boot_error_halt() needs a live Console reference, and the VFS mount
     * can fail before userspace or TTY initialization is complete. */
    static Console console;
    pe_loader::g_console_out = [](const char* text) { console.print(text); };

    if (have_gop)
    {
        console.attach(
            0,
            0,
            static_cast<int>(fb.Width),
            static_cast<int>(fb.Height));
    }
    else
    {
        console.attach(0, 0, 640, 480);
    }

    console.set_colors(
        0x00FFFFFF,
        0x00000000);
    console.clear();
    g_console_sink = &console;

    if (!vfs_init_from_ramfs()) {
        boot_error_halt(console, "initramfs mount failed; /bin/sh is unavailable");
    }
    blockos_tty_init();
    blockos::input::init();

    /*
     * Publish framebuffer to the userspace X11 KDrive backend.
     */

    if (have_gop)
    {
        struct BlockOSDisplayInfo
        {
            uint32_t magic;
            uint32_t version;
            uint64_t framebuffer_phys;
            uint64_t framebuffer_size;
            uint32_t width;
            uint32_t height;
            uint32_t stride;
            uint32_t bpp;
            uint32_t depth;
        };

        BlockOSDisplayInfo dinfo{
            0x424F5346u,
            1u,
            (uint64_t)(uintptr_t)fb.Base,
            (uint64_t)fb.PixelsPerScanLine *
                (uint64_t)fb.Height *
                4ull,
            fb.Width,
            fb.Height,
            fb.PixelsPerScanLine,
            32u,
            32u
        };

        vfs::create_directory("/system");
        vfs::write_file(
            "/system/display.info",
            reinterpret_cast<const uint8_t*>(&dinfo),
            sizeof(dinfo));

        if (!vfs::is_device("/devices/display"))
        {
            vfs::DeviceNodeInfo di{};

            di.type = vfs::DEVICE_GPU;
            di.device_id = 0;
            di.base = (uint64_t)(uintptr_t)fb.Base;
            di.size = dinfo.framebuffer_size;

            vfs::create_device_node(
                "/devices/display",
                di);
        }

        /* Session basics: systemd/D-Bus read /etc/machine-id, XDG clients use /run/user/<uid>. */
        if (!vfs::exists("/etc"))
            vfs::create_directory("/etc");
        if (!vfs::exists("/etc/machine-id"))
        {
            static const char machine_id[] = "b10cb10cb10cb10cb10cb10cb10cb10c\n";
            vfs::write_file("/etc/machine-id",
                            reinterpret_cast<const uint8_t*>(machine_id),
                            sizeof(machine_id) - 1);
        }
        if (!vfs::exists("/root"))
            vfs::create_directory("/root");
        if (!vfs::exists("/run"))
            vfs::create_directory("/run");
        if (!vfs::exists("/run/user"))
            vfs::create_directory("/run/user");
        if (!vfs::exists("/run/user/0"))
            vfs::create_directory("/run/user/0");
        /* D-Bus system bus socket directory. */
        if (!vfs::exists("/run/dbus"))
            vfs::create_directory("/run/dbus");
        /* NetworkManager runtime directories (pid file, devices, conf.d). */
        if (!vfs::exists("/run/NetworkManager"))
            vfs::create_directory("/run/NetworkManager");
        if (!vfs::exists("/run/NetworkManager/conf.d"))
            vfs::create_directory("/run/NetworkManager/conf.d");
        if (!vfs::exists("/run/NetworkManager/devices"))
            vfs::create_directory("/run/NetworkManager/devices");
        /* Per-user and system cache/state directories that KDE and fontconfig expect to exist and be writable. */
        const char* boot_dirs[] = { "/var", "/var/cache", "/var/cache/fontconfig", "/.cache", "/.cache/fontconfig",
                                    "/.local", "/.local/state", "/.config" };
        for (const char* d : boot_dirs) if (!vfs::exists(d)) vfs::create_directory(d);
        /* Minimal fontconfig configuration so the default config loads (no font directories yet). */
        if (!vfs::exists("/etc/fonts")) vfs::create_directory("/etc/fonts");
        if (!vfs::exists("/etc/fonts/fonts.conf")) {
            static const char fc_conf[] = "<?xml version=\"1.0\"?>\n<!DOCTYPE fontconfig SYSTEM \"fonts.dtd\">\n<fontconfig>\n  <cachedir>/.cache/fontconfig</cachedir>\n</fontconfig>\n";
            vfs::write_file("/etc/fonts/fonts.conf", (const uint8_t*)fc_conf, sizeof(fc_conf) - 1);
        }

        /* DRM-style GPU node for userspace (libdrm / kwin): same GOP framebuffer as /devices/display. */
        vfs::create_directory("/devices/dri");
        if (!vfs::is_device("/devices/dri/card0"))
        {
            vfs::DeviceNodeInfo di{};

            di.type = vfs::DEVICE_GPU;
            di.device_id = 1;
            di.base = (uint64_t)(uintptr_t)fb.Base;
            di.size = dinfo.framebuffer_size;

            g_gop_width = fb.Width;
            g_gop_height = fb.Height;
            g_gop_stride_px = fb.PixelsPerScanLine;
            vfs::create_device_node("/devices/dri/card0", di);
        }
        /* libdrm opens /dev/dri/card0 by name: point it at the GPU node. */
        if (!vfs::exists("/dev")) vfs::create_directory("/dev");
        if (!vfs::exists("/dev/dri")) vfs::create_directory("/dev/dri");
        if (!vfs::exists("/dev/dri/card0")) vfs::create_symlink("/devices/dri/card0", "/dev/dri/card0");
        /* The same GPU node serves as the render node: libdrm enumerates /dev/dri/renderD128 for render devices. */
        if (!vfs::exists("/dev/dri/renderD128")) vfs::create_symlink("/devices/dri/card0", "/dev/dri/renderD128");
        /* fbdev node for Qt linuxfb (QT_QPA_FB_FBDEV default /dev/fb0): same GOP framebuffer. */
        if (!vfs::exists("/dev/fb0")) vfs::create_symlink("/devices/display", "/dev/fb0");

        if (!vfs::is_device("/devices/x11-input"))
        {
            vfs::DeviceNodeInfo ii{};

            ii.type = vfs::DEVICE_INPUT;
            ii.device_id = 0;

            vfs::create_device_node(
                "/devices/x11-input",
                ii);
        }

    }

    process::init();

    /*
     * Keep block-device initialization because the filesystem/VFS
     * layer may depend on the discovered storage devices.
     *
     * The Console is the framebuffer-backed TTY output sink.
     */

    blockos_tty_set_output_callback(
        console_sink,
        nullptr);

#ifndef BLOCKOS_SERVER_MODE
    init_block_devices(
        console);
#endif

    // Register detected hardware device nodes in /devices/ and populate /proc/
    {
        vfs::create_directory("/devices");
        const auto& hwr = blockos_hw::last_report();
        if (virtio_blk::is_ready()) {
            vfs::DeviceNodeInfo di{};
            di.type = vfs::DEVICE_DISK;
            di.device_id = 0;
            di.size = virtio_blk::capacity_sectors() * 512ULL;
            vfs::create_device_node("/devices/virtio-blk0", di);
        }
        if (nvme::available()) {
            uint64_t blocks = 0;
            uint32_t bsz = 512;
            (void)nvme::identify_namespace(1, blocks, bsz);
            vfs::DeviceNodeInfo di{};
            di.type = vfs::DEVICE_DISK;
            di.device_id = 1;
            di.size = blocks * static_cast<uint64_t>(bsz ? bsz : 512u);
            vfs::create_device_node("/devices/nvme0", di);
        }
        if (ahci::available()) {
            vfs::DeviceNodeInfo di{};
            di.type = vfs::DEVICE_DISK;
            di.device_id = 2;
            di.size = 0;
            vfs::create_device_node("/devices/ahci0", di);
        }
        if (hwr.virtio_net || hwr.native_net || blockos::net::is_initialized()) {
            vfs::DeviceNodeInfo di{};
            di.type = vfs::DEVICE_NETWORK;
            di.device_id = 0;
            vfs::create_device_node("/devices/net0", di);
        }
        if (audio::is_ready() || hwr.hda) {
            vfs::DeviceNodeInfo di{};
            di.type = vfs::DEVICE_AUDIO;
            di.device_id = 0;
            vfs::create_device_node("/devices/audio0", di);
        }
        if (hwr.xhci) {
            vfs::DeviceNodeInfo di{};
            di.type = vfs::DEVICE_USB;
            di.device_id = 0;
            vfs::create_device_node("/devices/xhci0", di);
        }
        if (hwr.serial) {
            vfs::DeviceNodeInfo di{};
            di.type = vfs::DEVICE_CONSOLE;
            di.device_id = 1;
            vfs::create_device_node("/devices/ttyS0", di);
        }
        blockos::proc::init();
    }

#ifdef BLOCKOS_SERVER_MODE
    if (blockos::net::is_initialized())
        dynamic_net_stack.configure(1500000);
#else

    /*
     * ========================================================
     * Planet / Saturn boot splash
     * ========================================================
     */

    g_flush_fb = &fb;
    g_flush_backbuf = backbuf;

    draw_splash(
        (uint8_t*) backbuf,
        fb.Width,
        fb.Height);

    bb_blit_to_fb(
        &fb,
        (const uint8_t*) backbuf);

    /*
     * Wait for a key to dismiss the splash.
     */

    while (1)
    {
        blockos::input::poll_hardware();

        blockos::input::Event ev{};

        bool dismiss = false;

        while (blockos::input::read(&ev, 1) == 1)
        {
            if (ev.type ==
                    blockos::input::EVENT_KEYBOARD &&
                ev.pressed)
            {
                dismiss = true;
                break;
            }
        }

        if (!dismiss && serial::read_char_nonblocking() >= 0)
        {
            dismiss = true;
        }

        if (dismiss)
        {
            /*
             * Clear the boot splash from the real framebuffer before
             * entering userspace. The splash is rendered through the
             * backbuffer, so simply breaking out of the loop would leave
             * the last splash frame visible on the GOP framebuffer.
             */
            bb_clear(
                (uint8_t*) backbuf,
                fb.Width,
                fb.Height,
                0x00000000);

            bb_blit_to_fb(
                &fb,
                (const uint8_t*) backbuf);

            break;
        }

        __asm__ volatile("hlt");
    }

#endif

    // Render color-coded kernel boot hardware checklist ([  OK  ] / [ N/A  ] / [ FAIL ])
    // onto both the framebuffer console and serial output before starting /bin/sh.
    {
        auto emit_boot_check = [](const char* text, void*) {
            if (!text) return;
            if (g_console_sink) {
                for (size_t i = 0; text[i]; ++i)
                    g_console_sink->putc(text[i]);
            }
            serial::write_string(text);
        };
        blockos_hw::print_boot_checklist(emit_boot_check, nullptr);
        flush_console();
    }

    /*
     * ========================================================
     * First userspace program: /bin/sh
     * ========================================================
     */

    uint32_t shell_size = 0;

    /* PID 1 is dinit when the image ships it (System/bin/dinit); it starts the
     * console service from System/etc/dinit.d. Otherwise the boot shell runs. */
    const char* first_user = blockos_space_recovery_requested()
        ? "/bin/recovery"
        : "/bin/bsh";  /* BlockOS interactive boot shell; dinit (System/bin/dinit) is started from it until it runs as PID 1 */

    const uint8_t* shell_elf =
        vfs::read_file(
            first_user,
            &shell_size);

    if ((!shell_elf || shell_size == 0) && blockos_space_recovery_requested()) {
        first_user = "/bin/bsh";
        shell_elf = vfs::read_file(first_user, &shell_size);
    }

    /* The boot shell is /bin/bsh when the image has one. Otherwise use /bin/sh,
     * the minimal static shell that rootfs/ and userspace/sh provide. */
    if (!shell_elf || shell_size == 0) {
        first_user = "/bin/sh";
        shell_elf = vfs::read_file(first_user, &shell_size);
    }

    if (!shell_elf || shell_size == 0)
    {
        boot_error_halt(
            console,
            "no boot shell (/bin/bsh or /bin/sh) in the embedded RAMFS");
    }

    process::Process* shell_process =
        process::create(
            shell_elf,
            (size_t) shell_size,
            first_user);

    if (!shell_process)
    {
        boot_error_halt(
            console,
            "process::create failed for /bin/sh");
    }

    blockos::proc::refresh(shell_process);

    /*
     * Enter ring3 and run /bin/sh as the first userspace process.
     * Keyboard input is also serviced from the userspace syscall path
     * through blockos_kernel_poll_input().
     */
    service_tty_input();

    g_tty_keymap.set_hungarian(true);   /* Hungarian QWERTZ TTY layout */
    progress::arm();
    process::run(
        shell_process);

    /* Do not fail silently if the first userspace process returns. If it
     * ended on a CPU exception, say what happened. */
    {
        static char fault_msg[1024];
        if (blockos_fault_seen != 0)
        {
            static const char hex[] = "0123456789abcdef";
            auto put = [&](size_t& pos, const char* text) {
                while (*text && pos + 1 < sizeof(fault_msg)) fault_msg[pos++] = *text++;
            };
            auto put_hex = [&](size_t& pos, uint64_t v) {
                put(pos, "0x");
                bool started = false;
                for (int i = 60; i >= 0; i -= 4)
                {
                    unsigned d = (unsigned)((v >> i) & 0xF);
                    if (d == 0 && !started && i != 0) continue;   /* no leading zeros */
                    started = true;
                    if (pos + 1 < sizeof(fault_msg)) fault_msg[pos++] = hex[d];
                }
            };
            size_t pos = 0;
            put(pos, "process fault: vector=");
            put_hex(pos, blockos_fault_vector);
            put(pos, " error=");
            put_hex(pos, blockos_fault_error);
            put(pos, " rip=");
            put_hex(pos, blockos_fault_rip);
            if (auto* fp = process::current()) {
                put(pos, " pid=");
                put_hex(pos, fp->pid);
                put(pos, " ");
                put(pos, fp->name);
            }
            if (blockos_fault_vector == 14)
            {
                put(pos, " cr2=");
                put_hex(pos, blockos_fault_cr2);
            }
            {
                const auto& rec = allocator::get_record();
                put(pos, " heap=");
                put_hex(pos, rec.used);
                put(pos, " fail=");
                put_hex(pos, rec.alloc_failed);
                put(pos, " frees=");
                put_hex(pos, rec.free_count);
                put(pos, " shared_skips=");
                put_hex(pos, g_pml4_skips);
                put(pos, " bad_op=");
                put_hex(pos, allocator::bad_op());
                put(pos, " alias=");
                put_hex(pos, g_alias_hits);
                put(pos, " reaps=");
                put_hex(pos, g_reaps);
                put(pos, " rej=");
                put_hex(pos, rec.free_rejected);
                put(pos, " apid=");
                put_hex(pos, g_alias_pids);
                put(pos, " apa=");
                put_hex(pos, g_alias_first_pa);
                put(pos, " hb=");
                put_hex(pos, allocator::heap_begin());
                put(pos, " ava=");
                put_hex(pos, g_alias_first_va);
            }
            if (blockos_fault_proc_valid) {
                put(pos, " pid=");
                put_hex(pos, blockos_fault_proc[0]);
                put(pos, " brk=");
                put_hex(pos, blockos_fault_proc[1]);
                put(pos, "/");
                put_hex(pos, blockos_fault_proc[2]);
                put(pos, "/");
                put_hex(pos, blockos_fault_proc[3]);
                put(pos, " mmap=");
                put_hex(pos, blockos_fault_proc[4]);
            }
            put(pos, " bt=");
            for (uint64_t i = 0; i < blockos_fault_bt_count && i < 12; ++i) {
                put(pos, " ");
                put_hex(pos, blockos_fault_bt[i]);
            }
            fault_msg[pos] = 0;
            boot_error_halt(console, fault_msg);
        }

        boot_error_halt(
            console,
            "/bin/sh returned unexpectedly");
    }

    return EFI_SUCCESS;
}
