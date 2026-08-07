/*
 * injector - UART payload sideloader for iterative on-console testing.
 *
 * Boots, brings up UART_B (Joy-Con right rail, 115200 8N1) and then waits for
 * the host to push a payload over serial. The received image is verified
 * before it is ever executed, so a truncated or corrupted transfer can never
 * be jumped into.
 *
 * Intended loop, on a console whose boot payload is this injector (modchip or
 * RCM jig re-injects it every cold boot):
 *
 *     host: send payload  ->  injector verifies + executes it
 *     payload runs, prints over UART
 *     payload reboots ('R' in hwtest)  ->  modchip re-injects the injector
 *     host: send the next build ...
 *
 * so a full edit/build/run cycle needs nobody to touch the hardware.
 *
 * Wire protocol - host sends a one-byte command, device answers a '+'/'-'
 * line terminated with CRLF:
 *
 *   'P'  ping                        -> "+PONG <version>"
 *   'L'  load, followed by a 20-byte little-endian header:
 *            u32 magic     'I','N','J','1'
 *            u32 comp_size  bytes of LZ stream that follow
 *            u32 raw_size   size after decompression
 *            u32 crc_comp   CRC32 of the compressed bytes
 *            u32 crc_raw    CRC32 of the decompressed image
 *        then comp_size raw bytes.
 *        -> "+RDY"  header accepted, send the body
 *        -> "+OK <raw_size>"  body received, both CRCs verified
 *        -> "-ERR <reason>"   nothing is retained, nothing will run
 *   'X'  execute the verified image     -> "+EXEC" then jumps
 *   'R'  reboot into RCM                -> "+REBOOT"
 *   'I'  info                           -> "+INFO ..." chip / loaded state
 *
 * Integrity: the compressed stream is CRC32'd on arrival, and the
 * decompressed image is CRC32'd again after LZ_Uncompress. 'X' refuses to
 * jump unless the most recent load passed BOTH checks. A payload is never
 * executed on the strength of a length field alone.
 *
 * Compression is hekate's vendored LZ77 (bdk/libs/compr/lz.c, the Basic
 * Host-side packer: host_tools/lzpack.py.
 */

#include <bdk.h>
#include <gfx_utils.h>
#include <libs/compr/lz.h>

#include <string.h>

extern void pivot_stack(u32 stack);

#define INJ_VERSION "injector 1.0"
#define INJ_MAGIC   0x314A4E49u        /* 'I','N','J','1' little-endian */

/* Cap what we accept so a bogus header can't ask for a wild allocation.
 * Payloads live in IRAM once relocated; 0x30000 is the same ceiling hekate
 * uses for external payloads. */
#define MAX_RAW_SIZE  (0x30000u)
#define MAX_COMP_SIZE (0x30000u)

/* Time to wait for the next byte mid-transfer before giving up. */
#define RX_TIMEOUT_US (3u * 1000u * 1000u)

static u8  *g_image;          /* verified, decompressed payload */
static u32  g_image_size;
static bool g_image_valid;

/* ------------------------------------------------------------------ */

static void uart_puts(const char *s)
{
    uart_send(UART_B, (u8 *)s, strlen(s));
    uart_wait_xfer(UART_B, UART_TX_IDLE);
}

/* Status line to both the LCD and the host. */
static char _pbuf[192];
#define REPLY(...) do {                       \
    s_printf(_pbuf, __VA_ARGS__);             \
    uart_puts(_pbuf);                         \
    uart_puts("\r\n");                        \
    gfx_printf("%s\n", _pbuf);                \
} while (0)

/* Blocking single-byte read with timeout. Returns -1 on timeout. */
static int rx_byte(u32 timeout_us)
{
    u32 deadline = get_tmr_us() + timeout_us;
    for (;;) {
        u8 c;
        if (uart_recv(UART_B, &c, 1) == 1)
            return c;
        if ((s32)(get_tmr_us() - deadline) > 0)
            return -1;
    }
}

/* Read exactly `len` bytes. Returns false on timeout (partial data is
 * discarded by the caller - we never act on a short read). */
static bool rx_exact(u8 *dst, u32 len)
{
    for (u32 i = 0; i < len; i++) {
        int c = rx_byte(RX_TIMEOUT_US);
        if (c < 0)
            return false;
        dst[i] = (u8)c;
    }
    return true;
}

static u32 rd32(const u8 *p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

/* ------------------------------------------------------------------ */

static void cmd_load(void)
{
    u8 hdr[20];

    /* Any failure below leaves the previously loaded image invalidated:
     * a half-finished transfer must not leave something stale runnable. */
    g_image_valid = false;

    if (!rx_exact(hdr, sizeof(hdr))) {
        REPLY("-ERR header timeout");
        return;
    }
    u32 magic     = rd32(hdr + 0);
    u32 comp_size = rd32(hdr + 4);
    u32 raw_size  = rd32(hdr + 8);
    u32 crc_comp  = rd32(hdr + 12);
    u32 crc_raw   = rd32(hdr + 16);

    if (magic != INJ_MAGIC) {
        REPLY("-ERR bad magic %08X", magic);
        return;
    }
    if (!comp_size || comp_size > MAX_COMP_SIZE) {
        REPLY("-ERR comp_size %d", comp_size);
        return;
    }
    if (!raw_size || raw_size > MAX_RAW_SIZE) {
        REPLY("-ERR raw_size %d", raw_size);
        return;
    }

    u8 *comp = (u8 *)malloc(comp_size);
    u8 *raw  = (u8 *)malloc(raw_size + 16);   /* slack for the decoder */
    if (!comp || !raw) {
        free(comp); free(raw);
        REPLY("-ERR out of memory");
        return;
    }

    REPLY("+RDY %d", comp_size);

    if (!rx_exact(comp, comp_size)) {
        free(comp); free(raw);
        REPLY("-ERR body timeout");
        return;
    }

    /* Integrity gate 1: did the bytes survive the wire? */
    u32 got = crc32_calc(0, comp, comp_size);
    if (got != crc_comp) {
        free(comp); free(raw);
        REPLY("-ERR comp crc %08X want %08X", got, crc_comp);
        return;
    }

    u32 out_size = LZ_Uncompress(comp, raw, comp_size);
    free(comp);

    if (out_size != raw_size) {
        free(raw);
        REPLY("-ERR unpacked %d want %d", out_size, raw_size);
        return;
    }

    /* Integrity gate 2: did it decompress to exactly the image the host
     * built? Guards against a valid-looking stream that unpacks to junk. */
    got = crc32_calc(0, raw, raw_size);
    if (got != crc_raw) {
        free(raw);
        REPLY("-ERR raw crc %08X want %08X", got, crc_raw);
        return;
    }

    free(g_image);
    g_image      = raw;
    g_image_size = raw_size;
    g_image_valid = true;
    REPLY("+OK %d", raw_size);
}

static void cmd_exec(void)
{
    if (!g_image_valid) {
        REPLY("-ERR nothing verified to run");
        return;
    }
    REPLY("+EXEC %d", g_image_size);
    msleep(50);                  /* let the reply drain out of the FIFO */

    /* Payloads built from this tree (and hekate's, and every RCM payload
     * that starts with the standard relocator) copy themselves down to
     * their link address before running, so jumping at the staged DRAM
     * copy is enough - the relocator does the rest. */
    void (*entry)(void) = (void (*)(void))g_image;
    entry();

    /* Only reached if the payload returns, which none of ours do. */
    REPLY("-ERR payload returned");
}

/* Full PMIC power cycle, not a bare PMC MAIN_RST.
 *
 * MAIN_RST is only a warm reset into RCM; on a modchipped Mariko the console
 * then sits there silently - its RCM is patched, and the chip glitches at
 * power-on so a warm reset never re-triggers it. Measured on real hardware:
 * after a MAIN_RST the console went quiet and needed a manual power cycle.
 * SFT_RST with the wake event armed drops every rail and returns through POR,
 * which the modchip does catch, so this payload gets re-injected.
 *
 * Same as BDK's power_set_state(POWER_OFF_REBOOT) minus its hw_deinit(). */
static void cmd_reboot(void)
{
    REPLY("+REBOOT");
    msleep(50);

    u8 reg = i2c_recv_byte(I2C_5, MAX77620_I2C_ADDR, MAX77620_REG_ONOFFCNFG2);
    reg |= MAX77620_ONOFFCNFG2_SFT_RST_WK;   /* wake back up after the cycle */
    i2c_send_byte(I2C_5, MAX77620_I2C_ADDR, MAX77620_REG_ONOFFCNFG2, reg);
    i2c_send_byte(I2C_5, MAX77620_I2C_ADDR, MAX77620_REG_ONOFFCNFG1,
                  MAX77620_ONOFFCNFG1_SFT_RST);
    while (1)
        ;
}

static void cmd_info(void)
{
    u32 hidrev = APB_MISC(APB_MISC_GP_HIDREV);
    REPLY("+INFO %s chip=%s loaded=%s size=%d",
          INJ_VERSION,
          (((hidrev >> 4) & 0xF) == 2) ? "mariko" : "erista",
          g_image_valid ? "yes" : "no",
          g_image_size);
}

/* ------------------------------------------------------------------ */

void ipl_main(void)
{
    hw_init();
    pivot_stack(IPL_LOAD_ADDR);
    heap_init((void *)IPL_HEAP_START);

    /* UART_B RX needs more than hw_init's TX-only setup: route PG1 to the
     * UART controller, pull the idle-high line up (a passive USB-UART
     * adapter only drives while transmitting), power the Joy-Con-R rail
     * that feeds the chassis level-shifter, and gate PK3 on. Same sequence
     * hwtest uses - see the long note in its ipl_main. */
    gpio_config(GPIO_PORT_G, GPIO_PIN_1, GPIO_MODE_SPIO);
    PINMUX_AUX(PINMUX_AUX_UARTX_RX(UART_B)) = PINMUX_INPUT_ENABLE | PINMUX_PULL_UP;
    regulator_5v_enable(REGULATOR_5V_JC_R);
    PINMUX_AUX(PINMUX_AUX_GPIO_PK3) = PINMUX_DRIVE_4X | PINMUX_PULL_DOWN | 2;
    gpio_config(GPIO_PORT_K, GPIO_PIN_3, GPIO_MODE_GPIO);
    gpio_output_enable(GPIO_PORT_K, GPIO_PIN_3, GPIO_OUTPUT_ENABLE);
    gpio_write(GPIO_PORT_K, GPIO_PIN_3, GPIO_HIGH);

    display_init();
    u32 *fb = display_init_window_a_pitch();
    gfx_init_ctxt(fb, 1280, 720, 720);
    gfx_con_init();
    gfx_clear_grey(0x1B);
    display_backlight_pwm_init();
    display_backlight_brightness(100, 1000);

    gfx_printf("%s - waiting for host on UART_B (115200 8N1)\n", INJ_VERSION);
    uart_puts("\r\n");
    REPLY("+READY %s", INJ_VERSION);

    for (;;) {
        int c = rx_byte(1000000);
        switch (c) {
        case 'P': REPLY("+PONG %s", INJ_VERSION); break;
        case 'L': cmd_load();   break;
        case 'X': cmd_exec();   break;
        case 'R': cmd_reboot(); break;
        case 'I': cmd_info();   break;
        case -1:  break;                    /* idle tick */
        case '\r': case '\n': break;        /* ignore line noise */
        default:  REPLY("-ERR unknown cmd 0x%02X", c); break;
        }
    }
}
