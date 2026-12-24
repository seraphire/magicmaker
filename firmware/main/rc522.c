#include "rc522.h"
#include "config.h"
#include "readercheck.h"
#include "bootlog.h"

#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/spi_master.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "rc522";
static spi_device_handle_t s_spi = NULL;

// --- MFRC522 registers (subset) --------------------------------------------
#define CommandReg      0x01
#define CommIEnReg      0x02
#define CommIrqReg      0x04
#define DivIrqReg       0x05
#define ErrorReg        0x06
#define FIFODataReg     0x09
#define FIFOLevelReg    0x0A
#define ControlReg      0x0C
#define BitFramingReg   0x0D
#define CRCResultRegM   0x21
#define CRCResultRegL   0x22
#define ModeReg         0x11
#define TxControlReg    0x14
#define TxASKReg        0x15
#define TModeReg        0x2A
#define TPrescalerReg   0x2B
#define TReloadRegH     0x2C
#define TReloadRegL     0x2D
#define VersionReg      0x37

// --- commands --------------------------------------------------------------
#define PCD_IDLE        0x00
#define PCD_CALCCRC     0x03
#define PCD_TRANSCEIVE  0x0C
#define PCD_RESETPHASE  0x0F

#define PICC_REQIDL     0x26   // REQA - wake IDLE cards
#define PICC_REQALL     0x52   // WUPA - wake IDLE *and* halted cards
#define PICC_ANTICOLL   0x93   // anticollision / select, cascade level 1
#define PICC_ANTICOLL2  0x95   // anticollision / select, cascade level 2

// The cascade tag. When a level-1 anticollision comes back with this in its
// first byte, the four bytes are NOT a UID: they are CT || uid[0..2], and the
// rest of the UID is only obtainable at cascade level 2.
#define PICC_CASCADE_TAG 0x88

// SAK bit 3. Set = "there is another cascade level"; clear = the UID is
// complete. This is the authoritative answer, and the reason a SELECT has to
// happen at all: the cascade tag says a level 2 exists, the SAK confirms
// whether level 2 was the last one.
#define SAK_CASCADE     0x04

#define MI_OK           0
#define MI_NOTAGERR     1
#define MI_ERR          2

#define MAX_LEN         16

// The longest any one wait on the chip may take. Its own receive timer ends a
// wait after 15 ms, so this only bites when that timer is not running - a chip
// that has lost its set-up. It used to be a count of 2000 register reads, which
// is far longer and slowed the whole main loop.
#define CHIP_WAIT_US    (25 * 1000)

// ---------------------------------------------------------------------------
// Low-level register access. Each is one SPI transaction with hardware CS,
// which the MFRC522 SPI protocol is happy with.
//   write: address byte = (reg << 1) & 0x7E
//   read : address byte = ((reg << 1) & 0x7E) | 0x80
// ---------------------------------------------------------------------------
static void rc522_write(uint8_t reg, uint8_t val)
{
    uint8_t tx[2] = { (uint8_t)((reg << 1) & 0x7E), val };
    spi_transaction_t t = { .length = 16, .tx_buffer = tx };
    spi_device_polling_transmit(s_spi, &t);
}

static uint8_t rc522_read(uint8_t reg)
{
    uint8_t tx[2] = { (uint8_t)(((reg << 1) & 0x7E) | 0x80), 0x00 };
    uint8_t rx[2] = { 0, 0 };
    spi_transaction_t t = { .length = 16, .tx_buffer = tx, .rx_buffer = rx };
    spi_device_polling_transmit(s_spi, &t);
    return rx[1];
}

static void set_bits(uint8_t reg, uint8_t mask) { rc522_write(reg, rc522_read(reg) |  mask); }
static void clr_bits(uint8_t reg, uint8_t mask) { rc522_write(reg, rc522_read(reg) & ~mask); }

static void antenna_on(void)
{
    if (!(rc522_read(TxControlReg) & 0x03)) set_bits(TxControlReg, 0x03);
}

// ---------------------------------------------------------------------------
// Core transceive: push a command to the card and read back the response.
// ---------------------------------------------------------------------------
static uint8_t rc522_to_card(uint8_t cmd, uint8_t *send, uint8_t sendLen,
                             uint8_t *back, uint16_t *backLen)
{
    uint8_t status = MI_ERR;
    uint8_t irqEn = 0x00, waitIRq = 0x00, lastBits, n;
    int i;
    bool answered;

    if (cmd == PCD_TRANSCEIVE) { irqEn = 0x77; waitIRq = 0x30; }

    rc522_write(CommIEnReg, irqEn | 0x80);
    clr_bits(CommIrqReg, 0x80);
    set_bits(FIFOLevelReg, 0x80);            // flush FIFO
    rc522_write(CommandReg, PCD_IDLE);

    for (i = 0; i < sendLen; i++) rc522_write(FIFODataReg, send[i]);

    rc522_write(CommandReg, cmd);
    if (cmd == PCD_TRANSCEIVE) set_bits(BitFramingReg, 0x80);   // StartSend

    int64_t give_up = esp_timer_get_time() + CHIP_WAIT_US;
    do {
        n = rc522_read(CommIrqReg);
        answered = (n & 0x01) || (n & waitIRq);
    } while (!answered && esp_timer_get_time() < give_up);

    clr_bits(BitFramingReg, 0x80);

    if (answered && !(rc522_read(ErrorReg) & 0x1B)) {
        status = MI_OK;
        if (n & irqEn & 0x01) status = MI_NOTAGERR;
        if (cmd == PCD_TRANSCEIVE) {
            n = rc522_read(FIFOLevelReg);
            lastBits = rc522_read(ControlReg) & 0x07;
            if (lastBits) *backLen = (n - 1) * 8 + lastBits;
            else          *backLen = n * 8;
            if (n == 0)       n = 1;
            if (n > MAX_LEN)  n = MAX_LEN;
            for (i = 0; i < n; i++) back[i] = rc522_read(FIFODataReg);
        }
    }
    return status;
}

// CRC_A over `len` bytes, using the chip's own coprocessor rather than a table
// in flash. Needed by SELECT, which is the only command here that the card
// checksums - anticollision deliberately has no CRC, because a colliding
// response would never produce a valid one.
static void rc522_crc(const uint8_t *data, uint8_t len, uint8_t out[2])
{
    clr_bits(DivIrqReg, 0x04);               // clear CRCIRq
    set_bits(FIFOLevelReg, 0x80);            // flush FIFO
    for (uint8_t i = 0; i < len; i++) rc522_write(FIFODataReg, data[i]);
    rc522_write(CommandReg, PCD_CALCCRC);

    // Bounded, like rc522_to_card: a card pulled out of the field mid-command
    // must not wedge the poll task.
    int64_t give_up = esp_timer_get_time() + CHIP_WAIT_US;
    uint8_t n;
    do { n = rc522_read(DivIrqReg); } while (!(n & 0x04) && esp_timer_get_time() < give_up);

    out[0] = rc522_read(CRCResultRegL);
    out[1] = rc522_read(CRCResultRegM);
}

// One cascade level: anticollision to learn four bytes, then SELECT to commit
// to them and read the SAK.
//
// `cmd` is 0x93 (level 1) or 0x95 (level 2). On success `part` holds the four
// bytes and *sak the select acknowledge. The BCC is checked here rather than by
// the caller, because a bad checksum at level 1 and a bad one at level 2 are
// the same failure and deserve the same answer.
static rc522_stage_t cascade(uint8_t cmd, uint8_t part[4], uint8_t *sak)
{
    uint8_t  buf[MAX_LEN];
    uint16_t bits = 0;

    rc522_write(BitFramingReg, 0x00);        // full bytes
    buf[0] = cmd;
    buf[1] = 0x20;                           // NVB = 2 bytes: "send me all of it"
    if (rc522_to_card(PCD_TRANSCEIVE, buf, 2, buf, &bits) != MI_OK)
        return RC522_WOKE;

    if (!rc522_bcc_ok(buf)) return RC522_BCC;   // rc522_uid.c, and tested there

    memcpy(part, buf, 4);

    // SELECT: 7 bytes (cmd, NVB=0x70, the four UID bytes, BCC) plus CRC_A.
    uint8_t sel[9];
    sel[0] = cmd;
    sel[1] = 0x70;
    memcpy(sel + 2, buf, 5);                 // uid part + its BCC
    rc522_crc(sel, 7, sel + 7);

    if (rc522_to_card(PCD_TRANSCEIVE, sel, 9, buf, &bits) != MI_OK || bits < 8)
        return RC522_WOKE;

    *sak = buf[0];
    return RC522_OK;
}

uint8_t rc522_version(void) { return rc522_read(VersionReg); }

// Everything set-up writes that must still be there later. TxControl is the
// antenna: only its two enable bits are ours. ModeReg is written but not
// watched: nothing here depends on reading it back.
static const reader_reg_t s_regs[] = {
    { TModeReg,      0x8D, 0xFF },
    { TPrescalerReg, 0x3E, 0xFF },
    { TReloadRegL,   30,   0xFF },
    { TReloadRegH,   0,    0xFF },
    { TxASKReg,      0x40, 0xFF },
    { TxControlReg,  0x03, 0x03 },
};
#define N_REGS ((int)(sizeof(s_regs) / sizeof(s_regs[0])))

static uint32_t s_trusted;          // the ones that read back right at boot
static int64_t  s_next_check_us;
static int      s_fails;            // set-ups in a row that did not take
static uint32_t s_recovered;        // times this boot
static volatile bool s_drop;        // console asked for the fault, see rc522_drop()

static uint32_t regs_held(uint8_t got[])
{
    for (int i = 0; i < N_REGS; i++) got[i] = rc522_read(s_regs[i].reg);
    return reader_regs_held(s_regs, got, N_REGS);
}

// Reset the chip and write its set-up. Boot and recovery share it, so a
// recovery is the same thing a restart does. Blocks for ~105 ms.
static void rc522_setup(void)
{
    // Hard reset pulse, then soft reset.
    gpio_set_level(RC522_RST_GPIO, 0);
    vTaskDelay(pdMS_TO_TICKS(5) + 1);
    gpio_set_level(RC522_RST_GPIO, 1);
    vTaskDelay(pdMS_TO_TICKS(50));
    rc522_write(CommandReg, PCD_RESETPHASE);
    vTaskDelay(pdMS_TO_TICKS(50));

    // Timer + ASK modulation config (standard MFRC522 init).
    rc522_write(TModeReg,      0x8D);
    rc522_write(TPrescalerReg, 0x3E);
    rc522_write(TReloadRegL,   30);
    rc522_write(TReloadRegH,   0);
    rc522_write(TxASKReg,      0x40);
    rc522_write(ModeReg,       0x3D);
    antenna_on();
}

// The fault on purpose, to test the recovery: only a flag here, because the
// console is another task and the poll may be mid-transaction.
void rc522_drop(void) { s_drop = true; }

void rc522_keep_alive(void)
{
    int64_t now = esp_timer_get_time();
    if (s_drop) {
        s_drop = false;
        ESP_LOGW(TAG, "resetting the reader chip on request");
        rc522_write(CommandReg, PCD_RESETPHASE);
        s_next_check_us = now + READER_CHECK_MS * 1000LL;
        return;
    }
    if (!s_trusted || now < s_next_check_us) return;
    s_next_check_us = now + READER_CHECK_MS * 1000LL;

    uint8_t got[N_REGS];
    // Read twice before believing it: one garbled SPI byte is not a lost chip.
    if (reader_regs_ok(regs_held(got), s_trusted) ||
        reader_regs_ok(regs_held(got), s_trusted)) { s_fails = 0; return; }

    uint8_t v = rc522_version();
    rc522_setup();
    uint8_t after[N_REGS];
    bool ok = reader_regs_ok(regs_held(after), s_trusted);
    if (ok) { s_fails = 0; s_recovered++; }
    else    s_fails++;
    s_next_check_us = esp_timer_get_time() + reader_next_check_ms(s_fails) * 1000LL;

    // Kept with the clip lines as well: the recent log holds about a day, and
    // this is the line somebody comes looking for a week later.
    char line[160];
    snprintf(line, sizeof(line),
             "(%lld) reader lost its set-up (version %02X, timer %02X/%02X/%02X, antenna %02X) - %s, %lu time(s) since power-on\n",
             (long long)(now / 1000), v, got[0], got[1], got[2], got[5],
             ok ? "set up again" : "set-up did NOT take", (unsigned long)s_recovered);
    ESP_LOGW(TAG, "%.*s", (int)strlen(line) - 1, line);
    if (ok || s_fails == 1) bootlog_clip(line);     // a dead reader must not fill it
}

esp_err_t rc522_init(void)
{
    // RST pin: high = running.
    gpio_config_t rst = {
        .pin_bit_mask = 1ULL << RC522_RST_GPIO,
        .mode         = GPIO_MODE_OUTPUT,
    };
    gpio_config(&rst);
    gpio_set_level(RC522_RST_GPIO, 1);

    spi_bus_config_t buscfg = {
        .mosi_io_num     = RC522_MOSI_GPIO,
        .miso_io_num     = RC522_MISO_GPIO,
        .sclk_io_num     = RC522_SCK_GPIO,
        .quadwp_io_num   = -1,
        .quadhd_io_num   = -1,
        .max_transfer_sz = 64,
    };
    esp_err_t err = spi_bus_initialize(RC522_SPI_HOST, &buscfg, SPI_DMA_CH_AUTO);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;

    spi_device_interface_config_t devcfg = {
        .clock_speed_hz = RC522_SPI_HZ,
        .mode           = 0,
        .spics_io_num   = RC522_CS_GPIO,
        .queue_size     = 4,
    };
    err = spi_bus_add_device(RC522_SPI_HOST, &devcfg, &s_spi);
    if (err != ESP_OK) return err;

    rc522_setup();
    uint8_t got[N_REGS];
    s_trusted = regs_held(got);

    uint8_t v = rc522_version();
    // 0x82 is on this list because a reader on the bench reported it on
    // 22 Nov 2026 and read cards perfectly - consistently, over minutes, on
    // every heartbeat. A marginal MISO line gives a VARYING byte; a steady
    // unusual one is the chip's real answer. Only 0x00/0xFF mean "not there"
    // (trigger.c:286 is the only place that acts on this at all), so an
    // unrecognised-but-working reader should not be labelled in a way that
    // sends somebody hunting a fault that is not there.
    const char *tag = (v == 0x91 || v == 0x92) ? "genuine"
                    : (v == 0x88 || v == 0xB2) ? "clone"
                    : (v == 0x82)              ? "clone (seen on the bench, reads fine)"
                    : (v == 0x00 || v == 0xFF) ? "NO RESPONSE - check wiring/power!"
                    : "unknown";
    ESP_LOGI(TAG, "RC522 version 0x%02X (%s)", v, tag);
    if (s_trusted != (1u << N_REGS) - 1)
        ESP_LOGW(TAG, "set-up read back only in part (held 0x%02lX) - watching those",
                 (unsigned long)s_trusted);
    return ESP_OK;
}

static bool s_wupa = false;

void rc522_set_wupa(bool on) { s_wupa = on; }
bool rc522_get_wupa(void)    { return s_wupa; }

// Read a card's UID, running as many cascade levels as the card asks for.
//
// This used to stop after one level and report `uid_len = 4` unconditionally,
// which is correct for MIFARE Classic and WRONG for every 7-byte tag - NTAG,
// Ultralight, DESFire: the stickers and bands people actually own. A
// double-size UID answers level 1 with CT || uid[0..2], so the "UID" we stored
// for such a card was the constant 0x88 followed by three of its seven bytes.
// Not merely truncated - it did not contain the fourth byte at all, and every
// NTAG on the shelf enrolled under a key beginning 88.
//
// Ten-byte (triple-size) UIDs are deliberately NOT supported, and that is a
// decision rather than an omission: an NVS key holds 15 characters and ten
// bytes of hex needs twenty, so a third level could be read but never stored
// under the identity the rest of the system uses. Nothing in ISO 14443-A
// commerce ships one. If one ever taps, it is refused loudly below instead of
// being silently shortened into somebody else's card.
rc522_stage_t rc522_probe(uint8_t *uid, uint8_t *uid_len)
{
    uint8_t  buf[MAX_LEN];
    uint16_t bits = 0;

    // Wake: is a card in the field?
    rc522_write(BitFramingReg, 0x07);          // short frame (7 bits)
    buf[0] = s_wupa ? PICC_REQALL : PICC_REQIDL;
    if (rc522_to_card(PCD_TRANSCEIVE, buf, 1, buf, &bits) != MI_OK || bits != 0x10)
        return RC522_QUIET;

    // Everything below this line is TALKING TO THE CHIP. What the answers MEAN
    // lives in rc522_uid.c and is covered by `selftest`, so a device with no
    // reader still exercises the assembly - which is the half that was written
    // out of a spec rather than measured.
    uint8_t l1[4], l2[4], sak1 = 0, sak2 = 0;
    rc522_stage_t st = cascade(PICC_ANTICOLL, l1, &sak1);
    if (st != RC522_OK) return st;

    if (!rc522_uid_needs_l2(l1))
        return rc522_uid_assemble(l1, NULL, 0, uid, uid_len);

    st = cascade(PICC_ANTICOLL2, l2, &sak2);
    if (st != RC522_OK) return st;

    st = rc522_uid_assemble(l1, l2, sak2, uid, uid_len);
    if (st != RC522_OK)
        ESP_LOGW(TAG, "10-byte UID card - not supported, see rc522_uid.c");
    return st;
}

bool rc522_read_uid(uint8_t *uid, uint8_t *uid_len)
{
    return rc522_probe(uid, uid_len) == RC522_OK;
}
