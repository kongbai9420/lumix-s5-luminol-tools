/* 28-Slot Custom Camera SFX & DMA-Safe Focus Mute Plugin: sfx.s5p (strict FAT32 8.3)
 *
 * Purely dynamic SD-card plugin for Panasonic Lumix DC-S5 (MC801 V2.9) DevKit:
 *   - 0 bytes modified in NAND, ZERO touches to 0x0F000000 (20_osdover.bin FDL Font!)
 *   - Allocates DMA-safe silence (32 KiB, 128B aligned) and per-slot custom PCM buffers
 *     on demand from Core's managed DRAM heap (api->heap_alloc / api->heap_free:
 *     16 MiB Bank-0 official DRAM slab on real HW, automatic 4.53 MiB PB3 cave fallback)
 *     -> up to 3.0 s per slot at native 48,000 Hz 16-bit mono, with ~5.5 KiB plugin .bss!
 *   - Built-in 4 KiB streaming RIFF/WAVE loader & 16.16 fixed-point linear resampler
 *     directly to native hardware 48,000 Hz mono s16le (verified from 0x064C034A SP804
 *     Timer #3 constants: 0x44AA2 = 281,250 ticks/page @ 27 MHz) with 128B alignment
 *     and mandatory 2,048 B zero silent DMA tail
 *   - Strict FAT32 8.3 paths: A:\SFX\00.WAV..27.WAV (fallback A:\SFX\DEF.WAV, then B:\SFX\...)
 *   - Hot-unload & warm-reboot safe: registers api->register_deinit() AND hooks 0x0644F9BE
 *     (dram_sleep) to restore all 28 stock sound table entries atomically before freeing RAM
 */
#include <stddef.h>
#include "s5_plugin_abi.h"

#define FOURCC_SFX              0x58465353u /* "SSFX" */

/* Verified MC801 V2.9 03_program.bin audio, FS & power-off addresses (outside all 49 redlines) */
#define VA_SOUND_TABLE          0x06E35100u /* 28 x 32B sound descriptor table */
#define VA_AUDIO_PLAY           0x06479B38u /* AUDIO_PlaySound(id, vol: 1=low, 2=high; 0=mute!) */
#define VA_AUDIO_POST_CANCEL    0x064783DAu /* Non-blocking audio queue cancel msg=1 (front) */
#define VA_POWER_OFF_DRAM_SLEEP 0x0644F9BEu /* dram_sleep power-off entry */
#define VA_FS_PARSE_PATH        0x06426DA6u
#define VA_FS_OPEN              0x067DC0D4u
#define VA_FS_READ              0x06432F00u
#define VA_FS_CLOSE             0x067DA160u
#define FS_MODE_READ            0x0001u

#define SFX_PREVIEW_VOL_HIGH    2u          /* 0x06479E3C: 1=low, 2=high, 0->0xFF mute & filtered! */

#define SFX_SLOT_COUNT          28u
#define SFX_LIB_MAX             64u         /* Audio library capacity in A:\SFX\ / B:\SFX\ */
#define SFX_LIB_NAME_MAX        16u         /* Strict FAT32 8.3 WAV basename (<=12 chars + NUL) */
#define SFX_LIB_TITLE_MAX       32u         /* UTF-8 display title from SFX\NAMES.TXT */
#define SFX_TARGET_RATE         48000u      /* Native DC-S5 A-bank hardware SFX rate (0x064C034A) */
#define SFX_MAX_SLOT_SECS       3u          /* Max 3.0s per slot (288,000 B PCM @ 48 kHz mono) */
#define SFX_MAX_SLOT_SAMPLES    (SFX_TARGET_RATE * SFX_MAX_SLOT_SECS)
#define SFX_TAIL_BYTES          2048u       /* Mandatory silent DMA overrun tail */
#define SFX_DMA_ALIGN           128u        /* Hardware audio DMA + Cortex-A7 cache-line alignment */
#define SFX_SILENCE_BYTES       (32u * 1024u)
#define SFX_IO_CHUNK_BYTES      4096u

typedef struct {
    uint32_t id;
    uint32_t addr;         /* +0x04: Bank A primary PCM */
    uint32_t addr2;        /* +0x08: Bank A secondary PCM (bank_mode == 1) */
    uint32_t bank_b_addr;  /* +0x0C: Bank B primary PCM (variant == 3 -> 2*size bytes!) */
    uint32_t bank_b_addr2; /* +0x10: Bank B secondary PCM (variant == 3 && bank_mode == 1) */
    uint32_t size;         /* +0x14: Base PCM length (Bank A: 1*size; Bank B variant 3: 2*size) */
    uint32_t cfg_ptr;      /* +0x18: Per-slot gain/envelope halfword in 0x0631ACB0/AEE0 */
    uint32_t flags;        /* +0x1C */
} S5SoundEntry;

typedef struct {
    uint16_t channels;
    uint16_t bits;
    uint32_t sample_rate;
    uint32_t data_bytes;
} WavInfo;

typedef struct {
    uint32_t fd;
    uint32_t pos;
    uint32_t len;
    uint8_t  eof;
} WavReader;

typedef void     (*audio_play_fn)(uint32_t id, uint32_t vol);
typedef int32_t  (*audio_cancel_fn)(void);
typedef void     (*power_off_fn)(void);
typedef uint32_t (*fs_parse_fn)(const char *path, uint32_t *out_drv, const char **out_rel, uint16_t *out_flag);
typedef uint32_t (*fs_open_fn)(uint32_t drv, uint32_t *out_fd, const char *rel, uint32_t mode);
typedef uint32_t (*fs_read_fn)(uint32_t fd, void *buf, uint32_t flags, uint32_t len, uint32_t z, uint32_t *out_stat);
typedef uint32_t (*fs_close_fn)(uint32_t fd, uint32_t flags);

/* ============================================================================
 * Compact Relocatable State (~5.5 KiB .bss total — Zero-libc)
 * ============================================================================ */
static const S5CoreApi *s_api = 0;
static S5KvHandle       s_kv  = S5_KV_INVALID_HANDLE;
static uint8_t          s_unloading = 0u;

/* Single 4 KiB 64B-aligned (Cortex-A7 L1 D-Cache line) DMA streaming chunk buffer */
static uint8_t          s_io_chunk[SFX_IO_CHUNK_BYTES] __attribute__((aligned(64)));

/* Stock snapshot & Core-managed DRAM heap allocations */
static S5SoundEntry     s_stock_tbl[SFX_SLOT_COUNT];
static uint8_t          s_stock_saved = 0u;
static uint8_t         *s_silence_buf = 0;
static uint8_t         *s_slot_pcm_ptr[SFX_SLOT_COUNT];
static uint32_t         s_slot_pcm_size[SFX_SLOT_COUNT];
static uint32_t         s_slot_pcm_alloc[SFX_SLOT_COUNT];
static uint8_t          s_slot_has_custom[SFX_SLOT_COUNT];

/* User-configurable state (persisted via S5_UI_FLAG_PERSIST + KV) */
static int32_t          s_mute_focus = 0;
static int32_t          s_auto_load  = 0;
static int32_t          s_sel_order  = 0;  /* Start sequentially from slot 00 */
static uint32_t         s_slot_mask  = 0u; /* Bitmask of custom-enabled slots (0..27) persisted in KV */
static uint32_t         s_dma_busy_until_ms = 0u;
static uint8_t          s_dma_active        = 0u;

/* Audio Library & Per-Slot Custom WAV Bindings (~3.5 KiB .bss) */
static char             s_lib_names[SFX_LIB_MAX][SFX_LIB_NAME_MAX];
static char             s_lib_titles[SFX_LIB_MAX][SFX_LIB_TITLE_MAX];
static uint32_t         s_lib_cnt    = 0u;
static uint8_t          s_lib_scanned = 0u;
static int32_t          s_lib_sel    = 0;  /* 0 = restore stock, 1..s_lib_cnt = s_lib_names[sel-1] */
static char             s_slot_bind[SFX_SLOT_COUNT][SFX_LIB_NAME_MAX];

static uint32_t sfx_now_ms(void) {
    return *(const volatile uint32_t *)(uintptr_t)0x08AB6394u;
}

static void sfx_note_dma_play(uint32_t byte_len) {
    /* 48 kHz * 16-bit mono = 96 bytes/ms; add 120 ms hardware DMA & timer margin */
    uint32_t dur_ms = (byte_len / 96u) + 120u;
    if (dur_ms > 3200u) dur_ms = 3200u;
    s_dma_busy_until_ms = sfx_now_ms() + dur_ms;
    s_dma_active = 1u;
}

/* Actively cancel ANY in-flight audio playback (preview or stock-triggered) via 0x064783DA
 * and wait a short bounded hardware DMA settle window before freeing PCM buffers. */
static void sfx_wait_dma_idle(uint32_t min_settle_ms) {
    if (!s_api || !s_api->yield_ms) return;
    audio_cancel_fn cancel = (audio_cancel_fn)(uintptr_t)(VA_AUDIO_POST_CANCEL | 1u);
    (void)cancel();
    uint32_t wait_ms = min_settle_ms;
    if (s_dma_active) {
        int32_t rem = (int32_t)(s_dma_busy_until_ms - sfx_now_ms());
        if (rem > 0 && wait_ms < 120u)
            wait_ms = 120u;
    }
    if (wait_ms < 80u) wait_ms = 80u;
    uint32_t steps = (wait_ms + 9u) / 10u;
    if (steps > 40u) steps = 40u;
    for (uint32_t i = 0u; i < steps; ++i)
        s_api->yield_ms(10u);
    s_dma_active = 0u;
}

static const uint8_t SLOT_ORDER[SFX_SLOT_COUNT] = {
    0u,  1u,  2u,  3u,  4u,  5u,  6u,  7u,  8u,  9u,
    10u, 11u, 12u, 13u, 14u, 15u, 16u, 17u, 18u, 19u,
    20u, 21u, 22u, 23u, 24u, 25u, 26u, 27u,
};

static const char *const SLOT_ENUM_LABELS[SFX_SLOT_COUNT] = {
    "00 自拍倒计时", "01 对焦音(音1)", "02 对焦音(音2)", "03 对焦音(音3)",
    "04 警告提示音", "05 状态长音",   "06 录像开始音",  "07 完成长音",
    "08 短滴音",     "09 长滴音",     "10 双滴音",      "11 电子连拍(音1)",
    "12 电子连拍(音2)", "13 电子连拍(音3)", "14 慢门开启(音1)", "15 慢门开启(音2)",
    "16 慢门开启(音3)", "17 慢门关闭(音1)", "18 慢门关闭(音2)", "19 慢门关闭(音3)",
    "20 电子快门(音1)", "21 电子快门(音2)", "22 电子快门(音3)", "23 按键短音",
    "24 定时快门音", "25 备用音25",   "26 备用音26",    "27 循环警告音",
};

/* ============================================================================
 * Pure-Integer Helpers (Zero-libgcc, Unaligned-Safe)
 * ============================================================================ */

static uint16_t rd_u16le(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t rd_u32le(const uint8_t *p) {
    return (uint32_t)p[0]
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

static void mem_zero(void *dst, uint32_t n) {
    uint8_t *p = (uint8_t *)dst;
    while (n >= 4u && (((uintptr_t)p & 3u) == 0u)) {
        *(uint32_t *)p = 0u;
        p += 4u;
        n -= 4u;
    }
    while (n--) *p++ = 0u;
}

static void str_append(char *dst, uint32_t *pos, uint32_t cap, const char *s) {
    while (*s && *pos + 1u < cap) dst[(*pos)++] = *s++;
    if (*pos < cap) dst[*pos] = '\0';
}

static void str_append_u32(char *dst, uint32_t *pos, uint32_t cap, uint32_t v) {
    char tmp[12];
    uint32_t n = 0u;
    if (v == 0u) {
        if (*pos + 1u < cap) dst[(*pos)++] = '0';
        if (*pos < cap) dst[*pos] = '\0';
        return;
    }
    while (v > 0u && n < sizeof(tmp)) {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (n > 0u && *pos + 1u < cap)
        dst[(*pos)++] = tmp[--n];
    if (*pos < cap) dst[*pos] = '\0';
}

/* Pure bitwise (a * b) / d without __aeabi_uldivmod */
static uint32_t mul_div_u32(uint32_t a, uint32_t b, uint32_t d) {
    if (d == 0u) return 0u;
    uint64_t num = (uint64_t)a * (uint64_t)b;
    uint32_t q = 0u;
    uint64_t rem = 0u;
    for (int i = 63; i >= 0; --i) {
        rem = (rem << 1) | ((num >> (uint32_t)i) & 1u);
        if (rem >= (uint64_t)d) {
            rem -= (uint64_t)d;
            if (i < 32) q |= (1u << (uint32_t)i);
        }
    }
    return q;
}

static uint32_t selected_slot_id(void) {
    int32_t idx = s_sel_order;
    if (idx < 0 || idx >= (int32_t)SFX_SLOT_COUNT) idx = 0;
    return (uint32_t)SLOT_ORDER[idx];
}

static int is_focus_beep_slot(uint32_t slot) {
    return (slot >= 1u && slot <= 3u);
}

/* ============================================================================
 * Sound Table Access, DMA-Safe Mute & Core-Managed DRAM Heap Allocator
 * ============================================================================ */

static int sfx_has_heap(void) {
    return (s_api &&
            s_api->struct_size >= (uint32_t)(offsetof(S5CoreApi, heap_get_stats) + sizeof(s_api->heap_get_stats)) &&
            s_api->heap_alloc && s_api->heap_free && s_api->heap_get_stats) ? 1 : 0;
}

static void sfx_clean_entry(uint32_t slot) {
    if (s_api && slot < SFX_SLOT_COUNT) {
        s_api->dcache_clean(VA_SOUND_TABLE + slot * (uint32_t)sizeof(S5SoundEntry),
                            (uint32_t)sizeof(S5SoundEntry));
    }
}

static int sfx_ensure_silence_buf(void) {
    if (s_silence_buf) return 1;
    if (!sfx_has_heap()) return 0;
    uint8_t *buf = (uint8_t *)s_api->heap_alloc(SFX_SILENCE_BYTES, SFX_DMA_ALIGN);
    if (!buf) return 0;
    mem_zero(buf, SFX_SILENCE_BYTES);
    s_api->dcache_clean((uint32_t)(uintptr_t)buf, SFX_SILENCE_BYTES);
    s_silence_buf = buf;
    return 1;
}

static void sfx_snapshot_stock(void) {
    if (s_stock_saved) return;
    const volatile S5SoundEntry *tbl = (const volatile S5SoundEntry *)(uintptr_t)VA_SOUND_TABLE;
    for (uint32_t i = 0u; i < SFX_SLOT_COUNT; ++i) {
        s_stock_tbl[i].id           = tbl[i].id;
        s_stock_tbl[i].addr         = tbl[i].addr;
        s_stock_tbl[i].addr2        = tbl[i].addr2;
        s_stock_tbl[i].bank_b_addr  = tbl[i].bank_b_addr;
        s_stock_tbl[i].bank_b_addr2 = tbl[i].bank_b_addr2;
        s_stock_tbl[i].size         = tbl[i].size;
        s_stock_tbl[i].cfg_ptr      = tbl[i].cfg_ptr;
        s_stock_tbl[i].flags        = tbl[i].flags;
    }
    s_stock_saved = 1u;
}

static void sfx_pool_free_slot(uint32_t slot) {
    if (slot >= SFX_SLOT_COUNT) return;
    uint8_t *old_ptr = s_slot_pcm_ptr[slot];
    s_slot_has_custom[slot] = 0u;
    s_slot_pcm_ptr[slot]    = 0;
    s_slot_pcm_size[slot]   = 0u;
    s_slot_pcm_alloc[slot]  = 0u;
    if (old_ptr && sfx_has_heap())
        s_api->heap_free(old_ptr);
}

static uint32_t sfx_used_bytes(void) {
    uint32_t sum = s_silence_buf ? SFX_SILENCE_BYTES : 0u;
    for (uint32_t i = 0u; i < SFX_SLOT_COUNT; ++i)
        sum += s_slot_pcm_alloc[i];
    return sum;
}

static uint32_t sfx_custom_count(void) {
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < SFX_SLOT_COUNT; ++i) {
        if (s_slot_has_custom[i]) n++;
    }
    return n;
}

/* Apply effective (custom / muted / stock) pointer & size for one slot */
static void sfx_sync_slot_hw(uint32_t slot) {
    if (!s_stock_saved || slot >= SFX_SLOT_COUNT) return;
    volatile S5SoundEntry *tbl = (volatile S5SoundEntry *)(uintptr_t)VA_SOUND_TABLE;

    if (s_mute_focus && is_focus_beep_slot(slot)) {
        if (!sfx_ensure_silence_buf()) return;
        uint32_t sil_va  = (uint32_t)(uintptr_t)s_silence_buf;
        uint32_t keep_sz = s_stock_tbl[slot].size;
        if (keep_sz == 0u || keep_sz > (SFX_SILENCE_BYTES - SFX_TAIL_BYTES))
            keep_sz = 0x3880u;
        tbl[slot].addr  = sil_va;
        tbl[slot].addr2 = (s_stock_tbl[slot].addr2 != 0u) ? sil_va : 0u;
        /* Mute Bank B (+0x0C/+0x10) too when 2*keep_sz + tail fits in 32 KiB silence buf
         * (0x06479E5E multiplies size by 2 for variant==3 -> 2*0x3880 + 2048 = 30,976 <= 32,768). */
        if (keep_sz <= (SFX_SILENCE_BYTES - SFX_TAIL_BYTES) / 2u) {
            tbl[slot].bank_b_addr  = (s_stock_tbl[slot].bank_b_addr  != 0u) ? sil_va : 0u;
            tbl[slot].bank_b_addr2 = (s_stock_tbl[slot].bank_b_addr2 != 0u) ? sil_va : 0u;
        } else {
            tbl[slot].bank_b_addr  = s_stock_tbl[slot].bank_b_addr;
            tbl[slot].bank_b_addr2 = s_stock_tbl[slot].bank_b_addr2;
        }
        tbl[slot].size  = keep_sz;
    } else if (s_slot_has_custom[slot] && s_slot_pcm_ptr[slot] != 0 && s_slot_pcm_size[slot] > 0u) {
        /* 0x064C034A SP804 Timer #3 counts 1 x entry.size (page_size) for Bank A;
         * keep Bank B (+0x0C/+0x10) on stock ROM because variant==3 reads 2 x entry.size! */
        uint32_t pcm_va  = (uint32_t)(uintptr_t)s_slot_pcm_ptr[slot];
        uint32_t hw_size = (s_slot_pcm_size[slot] + 127u) & ~127u;
        tbl[slot].addr         = pcm_va;
        tbl[slot].addr2        = (s_stock_tbl[slot].addr2 != 0u) ? pcm_va : 0u;
        tbl[slot].bank_b_addr  = s_stock_tbl[slot].bank_b_addr;
        tbl[slot].bank_b_addr2 = s_stock_tbl[slot].bank_b_addr2;
        tbl[slot].size         = hw_size;
    } else {
        tbl[slot].addr         = s_stock_tbl[slot].addr;
        tbl[slot].addr2        = s_stock_tbl[slot].addr2;
        tbl[slot].bank_b_addr  = s_stock_tbl[slot].bank_b_addr;
        tbl[slot].bank_b_addr2 = s_stock_tbl[slot].bank_b_addr2;
        tbl[slot].size         = s_stock_tbl[slot].size;
    }
    sfx_clean_entry(slot);
}

static int sfx_has_core_fs(void) {
    return (s_api &&
            s_api->struct_size >= (uint32_t)(offsetof(S5CoreApi, file_close) + sizeof(s_api->file_close)) &&
            s_api->file_open && s_api->file_read && s_api->file_close) ? 1 : 0;
}

static void sfx_restore_all_stock_ram(int free_heap) {
    if (!s_stock_saved) return;
    volatile S5SoundEntry *tbl = (volatile S5SoundEntry *)(uintptr_t)VA_SOUND_TABLE;
    /* 1. Restore hardware sound descriptor table FIRST so DMA never reads freed memory */
    for (uint32_t i = 0u; i < SFX_SLOT_COUNT; ++i) {
        tbl[i].addr         = s_stock_tbl[i].addr;
        tbl[i].addr2        = s_stock_tbl[i].addr2;
        tbl[i].bank_b_addr  = s_stock_tbl[i].bank_b_addr;
        tbl[i].bank_b_addr2 = s_stock_tbl[i].bank_b_addr2;
        tbl[i].size         = s_stock_tbl[i].size;
    }
    if (s_api) {
        s_api->dcache_clean(VA_SOUND_TABLE, SFX_SLOT_COUNT * (uint32_t)sizeof(S5SoundEntry));
    }
    /* 2. Optionally return custom PCM + silence buffers to Core's managed DRAM heap */
    if (free_heap) {
        int any_alloc = (s_silence_buf != 0);
        for (uint32_t i = 0u; i < SFX_SLOT_COUNT && !any_alloc; ++i) {
            if (s_slot_pcm_ptr[i]) any_alloc = 1;
        }
        if (any_alloc)
            sfx_wait_dma_idle(120u);
        for (uint32_t i = 0u; i < SFX_SLOT_COUNT; ++i)
            sfx_pool_free_slot(i);
        if (s_silence_buf && sfx_has_heap()) {
            s_api->heap_free(s_silence_buf);
            s_silence_buf = 0;
        }
    }
}

/* ============================================================================
 * 4 KiB Streaming RIFF/WAVE Loader & 16.16 Resampler (Native 48,000 Hz Mono)
 * ============================================================================ */

static int wr_refill(WavReader *r) {
    if (r->eof) return 0;
    if (sfx_has_core_fs()) {
        uint32_t got = s_api->file_read(r->fd, s_io_chunk, SFX_IO_CHUNK_BYTES);
        if (got == 0u) {
            r->pos = 0u;
            r->len = 0u;
            r->eof = 1u;
            return 0;
        }
        r->pos = 0u;
        r->len = got;
        return 1;
    }
    fs_read_fn f_read = (fs_read_fn)(uintptr_t)(VA_FS_READ | 1u);
    if (s_api) s_api->dcache_clean_inv((uint32_t)(uintptr_t)s_io_chunk, SFX_IO_CHUNK_BYTES);
    uint32_t stat[2] = { 0u, 0u };
    if (f_read(r->fd, s_io_chunk, 0u, SFX_IO_CHUNK_BYTES, 0u, stat) != 0u || stat[1] == 0u) {
        r->pos = 0u;
        r->len = 0u;
        r->eof = 1u;
        return 0;
    }
    if (s_api) s_api->dcache_clean_inv((uint32_t)(uintptr_t)s_io_chunk, stat[1]);
    r->pos = 0u;
    r->len = stat[1];
    return 1;
}

static int wr_read_exact(WavReader *r, uint8_t *dst, uint32_t n) {
    uint32_t got = 0u;
    while (got < n) {
        if (r->pos >= r->len) {
            if (!wr_refill(r)) return 0;
        }
        uint32_t avail = r->len - r->pos;
        uint32_t take  = (n - got < avail) ? (n - got) : avail;
        for (uint32_t i = 0u; i < take; ++i)
            dst[got + i] = s_io_chunk[r->pos + i];
        r->pos += take;
        got    += take;
    }
    return 1;
}

static int wr_skip(WavReader *r, uint32_t n) {
    while (n > 0u) {
        if (r->pos >= r->len) {
            if (!wr_refill(r)) return 0;
        }
        uint32_t avail = r->len - r->pos;
        uint32_t take  = (n < avail) ? n : avail;
        r->pos += take;
        n      -= take;
    }
    return 1;
}

static int wr_read_mono_frame(WavReader *r, uint16_t ch, int16_t *out_sample) {
    uint8_t raw[4];
    uint32_t fb = (uint32_t)ch * 2u;
    if (!wr_read_exact(r, raw, fb)) return 0;
    if (ch == 1u) {
        *out_sample = (int16_t)rd_u16le(raw);
    } else {
        int32_t l = (int16_t)rd_u16le(raw + 0u);
        int32_t rr = (int16_t)rd_u16le(raw + 2u);
        *out_sample = (int16_t)((l + rr) >> 1);
    }
    return 1;
}

static void sfx_close_fd(uint32_t fd) {
    if (sfx_has_core_fs()) {
        s_api->file_close(fd);
    } else {
        fs_close_fn f_close = (fs_close_fn)(uintptr_t)(VA_FS_CLOSE | 1u);
        (void)f_close(fd, 0u);
    }
}

static int sfx_stream_wav_path(uint32_t slot, const char *path) {
    sfx_snapshot_stock();
    if (slot >= SFX_SLOT_COUNT || !path) return -1;

    uint32_t fd = 0u;
    if (sfx_has_core_fs()) {
        if (s_api->file_open(path, S5_FOPEN_READ, &fd) != 0)
            return -10; /* File not found */
    } else {
        fs_parse_fn f_parse = (fs_parse_fn)(uintptr_t)(VA_FS_PARSE_PATH | 1u);
        fs_open_fn  f_open  = (fs_open_fn)(uintptr_t)(VA_FS_OPEN | 1u);
        uint32_t drv = 0u;
        const char *rel = 0;
        uint16_t flag = 0u;
        if (f_parse(path, &drv, &rel, &flag) != 0u ||
            f_open(drv, &fd, rel, FS_MODE_READ) != 0u) {
            return -10; /* File not found */
        }
    }

    WavReader wr;
    wr.fd  = fd;
    wr.pos = 0u;
    wr.len = 0u;
    wr.eof = 0u;

    uint8_t hdr12[12];
    if (!wr_read_exact(&wr, hdr12, 12u) ||
        rd_u32le(hdr12 + 0u) != 0x46464952u || /* "RIFF" */
        rd_u32le(hdr12 + 8u) != 0x45564157u) { /* "WAVE" */
        sfx_close_fd(fd);
        return -2;
    }

    WavInfo wi;
    mem_zero(&wi, (uint32_t)sizeof(wi));
    int got_fmt = 0, got_data = 0;

    for (uint32_t iter = 0u; iter < 32u; ++iter) {
        uint8_t chdr[8];
        if (!wr_read_exact(&wr, chdr, 8u)) break;
        uint32_t cid = rd_u32le(chdr + 0u);
        uint32_t csz = rd_u32le(chdr + 4u);
        if (cid == 0x20746D66u) { /* "fmt " */
            if (csz < 16u || csz > 0x7FFFFFFEu) { sfx_close_fd(fd); return -3; }
            uint8_t fmt16[16];
            if (!wr_read_exact(&wr, fmt16, 16u)) { sfx_close_fd(fd); return -3; }
            uint16_t afmt   = rd_u16le(fmt16 + 0u);
            wi.channels     = rd_u16le(fmt16 + 2u);
            wi.sample_rate  = rd_u32le(fmt16 + 4u);
            wi.bits         = rd_u16le(fmt16 + 14u);
            if (afmt != 1u || wi.bits != 16u ||
                (wi.channels != 1u && wi.channels != 2u) ||
                wi.sample_rate < 8000u || wi.sample_rate > 96000u) {
                sfx_close_fd(fd);
                return -3;
            }
            got_fmt = 1;
            uint32_t rem = ((csz + 1u) & ~1u) - 16u;
            if (rem > 0u && !wr_skip(&wr, rem)) { sfx_close_fd(fd); return -3; }
        } else if (cid == 0x61746164u) { /* "data" */
            wi.data_bytes = csz;
            got_data = 1;
            break;
        } else {
            if (csz > 0x7FFFFFFEu) break;
            uint32_t skip = (csz + 1u) & ~1u;
            if (skip > 0u && !wr_skip(&wr, skip)) break;
        }
    }

    if (!got_fmt || !got_data || wi.data_bytes < 2u) {
        sfx_close_fd(fd);
        return -2;
    }

    uint32_t frame_bytes = (uint32_t)wi.channels * 2u;
    uint32_t in_frames   = wi.data_bytes / frame_bytes;
    if (in_frames == 0u) {
        sfx_close_fd(fd);
        return -4;
    }

    uint32_t out_samples = mul_div_u32(in_frames, SFX_TARGET_RATE, wi.sample_rate);
    if (out_samples == 0u) out_samples = 1u;
    if (out_samples > SFX_MAX_SLOT_SAMPLES) {
        sfx_close_fd(fd);
        return -6; /* Exceeds 3.0s per-slot limit */
    }

    if (!sfx_has_heap()) {
        sfx_close_fd(fd);
        return -5;
    }

    uint32_t pcm_bytes   = out_samples * 2u;
    uint32_t need_bytes  = pcm_bytes + SFX_TAIL_BYTES;
    uint32_t alloc_bytes = (need_bytes + 127u) & ~127u;
    uint8_t *old_ptr     = s_slot_pcm_ptr[slot];

    /* Allocate new buffer BEFORE freeing old_ptr so hardware DMA table never dangles.
     * If tight on space and this slot already holds a buffer, restore stock, drain DMA, and retry. */
    uint8_t *dst_raw = (uint8_t *)s_api->heap_alloc(alloc_bytes, SFX_DMA_ALIGN);
    if (!dst_raw && old_ptr) {
        s_slot_has_custom[slot] = 0u;
        s_slot_mask &= ~(1u << slot);
        sfx_sync_slot_hw(slot);
        sfx_wait_dma_idle(120u);
        sfx_pool_free_slot(slot);
        old_ptr = 0;
        dst_raw = (uint8_t *)s_api->heap_alloc(alloc_bytes, SFX_DMA_ALIGN);
    }
    if (!dst_raw) {
        sfx_close_fd(fd);
        return -5; /* Insufficient managed DRAM heap */
    }

    int16_t *dst = (int16_t *)(void *)dst_raw;
    uint32_t actual_out = 0u;
    uint32_t read_frames = 0u;

    if (wi.sample_rate == SFX_TARGET_RATE) {
        for (uint32_t i = 0u; i < out_samples; ++i) {
            int16_t smp = 0;
            if (!wr_read_mono_frame(&wr, wi.channels, &smp)) break;
            dst[actual_out++] = smp;
        }
        read_frames = actual_out;
    } else {
        uint32_t step_fp = mul_div_u32(wi.sample_rate, 65536u, SFX_TARGET_RATE);
        uint64_t pos_fp  = 0u; /* A valid clip can exceed 65,535 input frames. */
        int16_t s0 = 0, s1 = 0;
        uint32_t cur_idx = 0u;

        if (wr_read_mono_frame(&wr, wi.channels, &s0)) {
            read_frames = 1u;
            if (in_frames > 1u && wr_read_mono_frame(&wr, wi.channels, &s1)) {
                read_frames = 2u;
            } else {
                s1 = s0;
            }
            for (uint32_t i = 0u; i < out_samples && !wr.eof; ++i) {
                uint32_t f0   = (uint32_t)(pos_fp >> 16);
                uint32_t frac = (uint32_t)pos_fp & 0xFFFFu;
                while (cur_idx < f0) {
                    s0 = s1;
                    cur_idx++;
                    if (read_frames < in_frames && wr_read_mono_frame(&wr, wi.channels, &s1)) {
                        read_frames++;
                    } else {
                        s1 = s0;
                    }
                }
                int32_t interp = (int32_t)(((int64_t)(s1 - s0) * frac) >> 16);
                dst[actual_out++] = (int16_t)(s0 + interp);
                pos_fp += step_fp;
            }
        }
    }
    /* Downsampling can leave trailing input frames unread. Verify the rest of the data chunk. */
    int data_complete = actual_out == out_samples && !wr.eof &&
                        wr_skip(&wr, wi.data_bytes - read_frames * frame_bytes);
    sfx_close_fd(fd);

    if (!data_complete) {
        s_api->heap_free(dst_raw);
        return -4;
    }
    uint32_t final_pcm_bytes = actual_out * 2u;

    /* Mandatory 2,048-byte zero silent tail to prevent DMA overrun crackle */
    mem_zero(dst_raw + final_pcm_bytes, SFX_TAIL_BYTES);
    uint32_t clean_span = (final_pcm_bytes + SFX_TAIL_BYTES + 127u) & ~127u;
    if (clean_span > alloc_bytes) clean_span = alloc_bytes;
    s_api->dcache_clean((uint32_t)(uintptr_t)dst_raw, clean_span);

    /* Atomically swap hardware table to new buffer, wait for DMA settle, THEN free previous buffer */
    s_slot_pcm_ptr[slot]    = dst_raw;
    s_slot_pcm_size[slot]   = final_pcm_bytes;
    s_slot_pcm_alloc[slot]  = alloc_bytes;
    s_slot_has_custom[slot] = 1u;
    sfx_sync_slot_hw(slot);
    if (old_ptr) {
        sfx_wait_dma_idle(120u);
        s_api->heap_free(old_ptr);
    }
    return 0;
}

/* Build strict FAT32 8.3 path: "<drv>:\SFX\<name>" */
static char sfx_upper_ascii(char c) {
    return (c >= 'a' && c <= 'z') ? (char)(c - ('a' - 'A')) : c;
}

static int sfx_is_83_char(char c) {
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) return 1;
    if (c == '_' || c == '-') return 1;
    return 0;
}

static int sfx_str_cmp_ci(const char *a, const char *b) {
    while (*a && *b) {
        char ca = sfx_upper_ascii(*a++);
        char cb = sfx_upper_ascii(*b++);
        if (ca != cb) return (int)(unsigned char)ca - (int)(unsigned char)cb;
    }
    return (int)(unsigned char)sfx_upper_ascii(*a) - (int)(unsigned char)sfx_upper_ascii(*b);
}

static void sfx_strcpy_lim(char *dst, uint32_t cap, const char *src) {
    if (!dst || cap == 0u) return;
    uint32_t i = 0u;
    if (src) {
        while (src[i] && i + 1u < cap) { dst[i] = src[i]; ++i; }
    }
    dst[i] = '\0';
}

static int sfx_norm_wav_83(const char *in, char out[SFX_LIB_NAME_MAX]) {
    if (!in || in[0] == '\0' || in[0] == '.') return 0;
    uint32_t blen = 0u, elen = 0u, o = 0u;
    int in_ext = 0;
    for (const char *p = in; *p; ++p) {
        char c = *p;
        if (c == '.') {
            if (in_ext || blen == 0u) return 0;
            in_ext = 1;
            out[o++] = '.';
        } else {
            if (!sfx_is_83_char(c)) return 0;
            if (!in_ext) {
                if (++blen > 8u) return 0;
            } else {
                if (++elen > 3u) return 0;
            }
            if (o + 1u >= SFX_LIB_NAME_MAX) return 0;
            out[o++] = sfx_upper_ascii(c);
        }
    }
    out[o] = '\0';
    if (!in_ext || elen != 3u) return 0;
    if (out[o - 3u] != 'W' || out[o - 2u] != 'A' || out[o - 1u] != 'V') return 0;
    return 1;
}

static int sfx_lib_dir_cb(const S5DirEntry *ent, void *ctx) {
    (void)ctx;
    if (!ent || s_lib_cnt >= SFX_LIB_MAX) return 0;
    if ((ent->attr & (S5_DIR_ATTR_DIR | S5_DIR_ATTR_VOLUME | S5_DIR_ATTR_SYSTEM)) != 0u) return 1;
    char norm[SFX_LIB_NAME_MAX];
    if (!sfx_norm_wav_83(ent->name, norm)) return 1;
    for (uint32_t i = 0u; i < s_lib_cnt; ++i) {
        if (sfx_str_cmp_ci(s_lib_names[i], norm) == 0) return 1;
    }
    sfx_strcpy_lim(s_lib_names[s_lib_cnt], SFX_LIB_NAME_MAX, norm);
    s_lib_cnt++;
    return 1;
}

static void sfx_sync_lib_sel_to_slot(uint32_t slot) {
    s_lib_sel = 0;
    if (slot >= SFX_SLOT_COUNT || s_slot_bind[slot][0] == '\0') return;
    for (uint32_t i = 0u; i < s_lib_cnt; ++i) {
        if (sfx_str_cmp_ci(s_lib_names[i], s_slot_bind[slot]) == 0) {
            s_lib_sel = (int32_t)(i + 1u);
            return;
        }
    }
}

static void sfx_load_lib_titles(void) {
    for (uint32_t i = 0u; i < s_lib_cnt; ++i)
        s_lib_titles[i][0] = '\0';
    if (!s_api || !s_api->file_read_all || s_lib_cnt == 0u) return;

    uint32_t nread = 0u;
    int ok = (s_api->file_read_all("A:\\SFX\\NAMES.TXT", s_io_chunk, SFX_IO_CHUNK_BYTES - 1u, &nread) == 0 && nread > 0u);
    if (!ok) {
        ok = (s_api->file_read_all("B:\\SFX\\NAMES.TXT", s_io_chunk, SFX_IO_CHUNK_BYTES - 1u, &nread) == 0 && nread > 0u);
    }
    if (!ok) return;
    s_io_chunk[nread] = '\0';

    uint32_t pos = 0u;
    /* Skip UTF-8 BOM if present */
    if (nread >= 3u && s_io_chunk[0] == 0xEFu && s_io_chunk[1] == 0xBBu && s_io_chunk[2] == 0xBFu)
        pos = 3u;

    while (pos < nread) {
        uint32_t line_start = pos;
        while (pos < nread && s_io_chunk[pos] != '\n' && s_io_chunk[pos] != '\r')
            ++pos;
        uint32_t line_end = pos;
        while (pos < nread && (s_io_chunk[pos] == '\n' || s_io_chunk[pos] == '\r'))
            ++pos;

        while (line_start < line_end && (s_io_chunk[line_start] == ' ' || s_io_chunk[line_start] == '\t'))
            ++line_start;
        if (line_start >= line_end || s_io_chunk[line_start] == '#') continue;

        uint32_t eq = line_start;
        while (eq < line_end && s_io_chunk[eq] != '=') ++eq;
        if (eq == line_start || eq + 1u >= line_end) continue;

        uint32_t k_end = eq;
        while (k_end > line_start && (s_io_chunk[k_end - 1u] == ' ' || s_io_chunk[k_end - 1u] == '\t'))
            --k_end;

        char key_raw[SFX_LIB_NAME_MAX];
        uint32_t klen = k_end - line_start;
        if (klen == 0u || klen >= sizeof(key_raw)) continue;
        for (uint32_t i = 0u; i < klen; ++i) key_raw[i] = (char)s_io_chunk[line_start + i];
        key_raw[klen] = '\0';

        char key_norm[SFX_LIB_NAME_MAX];
        if (!sfx_norm_wav_83(key_raw, key_norm)) continue;

        uint32_t v_start = eq + 1u;
        while (v_start < line_end && (s_io_chunk[v_start] == ' ' || s_io_chunk[v_start] == '\t'))
            ++v_start;
        uint32_t v_end = line_end;
        while (v_end > v_start && (s_io_chunk[v_end - 1u] == ' ' || s_io_chunk[v_end - 1u] == '\t'))
            --v_end;
        if (v_end <= v_start) continue;

        for (uint32_t i = 0u; i < s_lib_cnt; ++i) {
            if (sfx_str_cmp_ci(s_lib_names[i], key_norm) == 0) {
                uint32_t tlen = v_end - v_start;
                if (tlen >= SFX_LIB_TITLE_MAX) {
                    tlen = SFX_LIB_TITLE_MAX - 1u;
                    /* Avoid splitting a multi-byte UTF-8 sequence at boundary */
                    while (tlen > 0u && ((s_io_chunk[v_start + tlen] & 0xC0u) == 0x80u))
                        --tlen;
                }
                for (uint32_t j = 0u; j < tlen; ++j)
                    s_lib_titles[i][j] = (char)s_io_chunk[v_start + j];
                s_lib_titles[i][tlen] = '\0';
                break;
            }
        }
    }
}

static const char *sfx_display_for_idx(uint32_t idx) {
    if (idx >= s_lib_cnt) return "";
    return (s_lib_titles[idx][0] != '\0') ? s_lib_titles[idx] : s_lib_names[idx];
}

static const char *sfx_display_for_name(const char *fname) {
    if (!fname || fname[0] == '\0') return "";
    for (uint32_t i = 0u; i < s_lib_cnt; ++i) {
        if (sfx_str_cmp_ci(s_lib_names[i], fname) == 0) {
            return (s_lib_titles[i][0] != '\0') ? s_lib_titles[i] : s_lib_names[i];
        }
    }
    return fname;
}

static uint32_t sfx_scan_library(void) {
    s_lib_cnt = 0u;
    s_lib_scanned = 1u;
    if (!s_api || !s_api->dir_list) return 0u;
    (void)s_api->dir_list("A:\\SFX", sfx_lib_dir_cb, 0);
    if (s_lib_cnt < SFX_LIB_MAX)
        (void)s_api->dir_list("B:\\SFX", sfx_lib_dir_cb, 0);
    /* Insertion sort alphabetically for clean browsing */
    for (uint32_t i = 1u; i < s_lib_cnt; ++i) {
        char key[SFX_LIB_NAME_MAX];
        sfx_strcpy_lim(key, SFX_LIB_NAME_MAX, s_lib_names[i]);
        int32_t j = (int32_t)i - 1;
        while (j >= 0 && sfx_str_cmp_ci(s_lib_names[j], key) > 0) {
            sfx_strcpy_lim(s_lib_names[j + 1], SFX_LIB_NAME_MAX, s_lib_names[j]);
            --j;
        }
        sfx_strcpy_lim(s_lib_names[j + 1], SFX_LIB_NAME_MAX, key);
    }
    sfx_load_lib_titles();
    sfx_sync_lib_sel_to_slot(selected_slot_id());
    return s_lib_cnt;
}

static int sfx_load_named_sd(uint32_t slot, const char *fname) {
    if (!s_api || slot >= SFX_SLOT_COUNT || !fname || fname[0] == '\0') return -1;
    char path[28];
    int last_err = -10;
    for (uint32_t d = 0u; d < 2u; ++d) {
        uint32_t p = 0u;
        path[p++] = (d == 0u) ? 'A' : 'B';
        path[p++] = ':'; path[p++] = '\\';
        path[p++] = 'S'; path[p++] = 'F'; path[p++] = 'X'; path[p++] = '\\';
        for (uint32_t i = 0u; fname[i] && p + 1u < sizeof(path); ++i)
            path[p++] = fname[i];
        path[p] = '\0';
        int rc = sfx_stream_wav_path(slot, path);
        if (rc == 0) return 0;
        if (rc != -10) last_err = rc;
    }
    return last_err;
}

static void sfx_kv_bind_key(uint32_t slot, char key[4]) {
    key[0] = 'b';
    key[1] = (char)('0' + (slot / 10u));
    key[2] = (char)('0' + (slot % 10u));
    key[3] = '\0';
}

static void sfx_persist_slot_bind(uint32_t slot) {
    if (!s_api || s_kv == S5_KV_INVALID_HANDLE || slot >= SFX_SLOT_COUNT) return;
    char key[4];
    sfx_kv_bind_key(slot, key);
    if (s_slot_bind[slot][0] != '\0') {
        if (s_api->kv_set_str) (void)s_api->kv_set_str(s_kv, key, s_slot_bind[slot]);
    } else {
        if (s_api->kv_del) (void)s_api->kv_del(s_kv, key);
    }
}

/* Build strict FAT32 8.3 path: "<drv>:\SFX\<XX>.WAV" or "<drv>:\SFX\DEF.WAV" */
static int sfx_load_slot_sd(uint32_t slot, int allow_def_fallback) {
    if (!s_api || slot >= SFX_SLOT_COUNT) return -1;
    char path[20];
    int last_err = -10;

    for (uint32_t d = 0u; d < 2u; ++d) {
        path[0]  = (d == 0u) ? 'A' : 'B';
        path[1]  = ':';  path[2]  = '\\'; path[3]  = 'S';
        path[4]  = 'F';  path[5]  = 'X';  path[6]  = '\\';
        path[7]  = (char)('0' + (slot / 10u));
        path[8]  = (char)('0' + (slot % 10u));
        path[9]  = '.';  path[10] = 'W';  path[11] = 'A';
        path[12] = 'V';  path[13] = '\0';
        int rc = sfx_stream_wav_path(slot, path);
        if (rc == 0) return 0;
        if (rc != -10) last_err = rc;
    }

    if (allow_def_fallback && last_err == -10) {
        for (uint32_t d = 0u; d < 2u; ++d) {
            path[0]  = (d == 0u) ? 'A' : 'B';
            path[1]  = ':';  path[2]  = '\\'; path[3]  = 'S';
            path[4]  = 'F';  path[5]  = 'X';  path[6]  = '\\';
            path[7]  = 'D';  path[8]  = 'E';  path[9]  = 'F';
            path[10] = '.';  path[11] = 'W';  path[12] = 'A';
            path[13] = 'V';  path[14] = '\0';
            int rc = sfx_stream_wav_path(slot, path);
            if (rc == 0) return 0;
            if (rc != -10) last_err = rc;
        }
    }
    return last_err;
}

static uint32_t sfx_pick_preview_slot(uint32_t target_slot) {
    static const uint8_t cands[3] = { 26u, 25u, 27u };
    for (uint32_t i = 0u; i < 3u; ++i) {
        uint32_t c = cands[i];
        if (c != target_slot && s_slot_bind[c][0] == '\0' && !(s_slot_mask & (1u << c)))
            return c;
    }
    return 0xFFu;
}

static void sfx_release_all_preview_slots(void) {
    static const uint8_t cands[3] = { 25u, 26u, 27u };
    for (uint32_t i = 0u; i < 3u; ++i) {
        uint32_t c = cands[i];
        if (s_slot_bind[c][0] != '\0' || (s_slot_mask & (1u << c))) continue;
        int had_buf = (s_slot_pcm_ptr[c] != 0);
        if (had_buf || s_slot_has_custom[c]) {
            s_slot_has_custom[c] = 0u;
            sfx_sync_slot_hw(c);
            if (had_buf) {
                sfx_wait_dma_idle(120u);
                sfx_pool_free_slot(c);
            }
        } else {
            /* 恢复可能被试听原厂默认临时改写的硬件表项 */
            sfx_sync_slot_hw(c);
        }
    }
}

static uint32_t sfx_reload_all_bound(uint32_t *out_too_large) {
    uint32_t loaded = 0u;
    uint32_t too_large = 0u;
    for (uint32_t i = 0u; i < SFX_SLOT_COUNT; ++i) {
        if (s_unloading) break;
        if (s_slot_bind[i][0] != '\0') {
            int rc = sfx_load_named_sd(i, s_slot_bind[i]);
            if (rc == 0) {
                s_slot_mask |= (1u << i);
                loaded++;
            } else {
                if (rc == -6) too_large++;
                /* 保留绑定名，硬件槽回退原厂并释放旧缓冲，避免 SD 卡暂时未就绪丢失配置 */
                int had_buf = (s_slot_pcm_ptr[i] != 0);
                s_slot_has_custom[i] = 0u;
                sfx_sync_slot_hw(i);
                if (had_buf) {
                    sfx_wait_dma_idle(120u);
                    sfx_pool_free_slot(i);
                }
            }
        } else if (s_slot_mask & (1u << i)) {
            int rc = sfx_load_slot_sd(i, 1);
            if (rc == 0) {
                loaded++;
            } else {
                if (rc == -6) too_large++;
                int had_buf = (s_slot_pcm_ptr[i] != 0);
                s_slot_has_custom[i] = 0u;
                s_slot_mask &= ~(1u << i);
                sfx_sync_slot_hw(i);
                if (had_buf) {
                    sfx_wait_dma_idle(120u);
                    sfx_pool_free_slot(i);
                }
            }
        } else if (s_slot_has_custom[i] || s_slot_pcm_ptr[i] != 0) {
            int had_buf = (s_slot_pcm_ptr[i] != 0);
            s_slot_has_custom[i] = 0u;
            sfx_sync_slot_hw(i);
            if (had_buf) {
                sfx_wait_dma_idle(120u);
                sfx_pool_free_slot(i);
            }
        }
    }
    if (out_too_large) *out_too_large = too_large;
    return loaded;
}

static void sfx_persist_now(int flush_if_open) {
    if (!s_api) return;
    if (s_kv != S5_KV_INVALID_HANDLE) {
        (void)s_api->kv_set_u32(s_kv, "slots", s_slot_mask);
        (void)s_api->kv_set_i32(s_kv, "_ui.1", s_mute_focus);
        (void)s_api->kv_set_i32(s_kv, "_ui.2", s_auto_load);
    }
    if (flush_if_open && s_api->ui_is_open()) {
        s_api->ui_mark_cfg_dirty();
        (void)s_api->kv_flush();
    }
}

/* ============================================================================
 * Lifecycle Hooks (Warm-Reboot dram_sleep + DevLink Hot-Unload via Core ABI v3 on_deinit)
 * ============================================================================ */

/* ============================================================================
 * Declarative UI Callbacks
 * ============================================================================ */

static int32_t sfx_get_i32(void *ctx) {
    return *(int32_t *)ctx;
}

static void sfx_set_mute_focus(void *ctx, int32_t v) {
    int32_t nv = v ? 1 : 0;
    if (nv == *(int32_t *)ctx && (!nv || s_silence_buf != 0) &&
        s_api && s_api->ui_is_open && !s_api->ui_is_open()) {
        return;
    }
    if (nv && !sfx_ensure_silence_buf()) {
        *(int32_t *)ctx = 0;
        if (s_api) {
            s_api->ui_invalidate();
            s_api->ui_toast("静音缓冲分配失败(内存不足)", 1800u);
        }
        return;
    }
    *(int32_t *)ctx = nv;
    for (uint32_t id = 1u; id <= 3u; ++id)
        sfx_sync_slot_hw(id);
    if (!s_mute_focus && s_silence_buf && sfx_has_heap()) {
        sfx_wait_dma_idle(120u);
        s_api->heap_free(s_silence_buf);
        s_silence_buf = 0;
    }
    sfx_persist_now(1);
    if (s_api) s_api->ui_invalidate();
}

static void sfx_set_auto_load(void *ctx, int32_t v) {
    int32_t nv = v ? 1 : 0;
    int32_t prev = *(int32_t *)ctx;
    *(int32_t *)ctx = nv;
    uint32_t loaded = 0u, too_large = 0u;
    if (nv && !prev)
        loaded = sfx_reload_all_bound(&too_large);
    sfx_persist_now(1);
    if (s_api) {
        s_api->ui_invalidate();
        if (nv && !prev) {
            if (loaded > 0u) {
                char msg[40]; uint32_t p = 0u; msg[0] = '\0';
                str_append(msg, &p, sizeof(msg), "已开启，加载 ");
                str_append_u32(msg, &p, sizeof(msg), loaded);
                str_append(msg, &p, sizeof(msg), too_large ? " 项(有超3秒)" : " 项音效");
                s_api->ui_toast(msg, 1600u);
            } else if (too_large > 0u) {
                s_api->ui_toast("音频超过3秒无法加载", 1800u);
            } else {
                s_api->ui_toast("已开启(暂无已保存音效)", 1600u);
            }
        } else if (!nv && prev) {
            s_api->ui_toast("已关闭(下次开机生效)", 1500u);
        }
    }
}

static void sfx_set_sel_slot(void *ctx, int32_t v) {
    if (v < 0) v = 0;
    if (v >= (int32_t)SFX_SLOT_COUNT) v = (int32_t)(SFX_SLOT_COUNT - 1u);
    *(int32_t *)ctx = v;
    sfx_release_all_preview_slots();
    if (!s_lib_scanned) (void)sfx_scan_library();
    sfx_sync_lib_sel_to_slot(selected_slot_id());
    if (s_api) s_api->ui_invalidate();
}

static int32_t sfx_get_lib_sel(void *ctx) {
    (void)ctx;
    if (s_lib_sel < 0) s_lib_sel = 0;
    if ((uint32_t)s_lib_sel > s_lib_cnt) s_lib_sel = (int32_t)s_lib_cnt;
    return s_lib_sel;
}

static void sfx_set_lib_sel(void *ctx, int32_t v) {
    (void)ctx;
    if (!s_lib_scanned) (void)sfx_scan_library();
    if (s_lib_cnt == 0u) {
        s_lib_sel = 0;
    } else {
        if (v < 0) v = (int32_t)s_lib_cnt;
        else if ((uint32_t)v > s_lib_cnt) v = 0;
        s_lib_sel = v;
    }
    if (s_api) s_api->ui_invalidate();
}

static void sfx_fmt_lib_sel(void *ctx, char *buf, uint32_t max_len) {
    (void)ctx;
    uint32_t pos = 0u;
    if (max_len < 8u) return;
    buf[0] = '\0';
    if (!s_lib_scanned) {
        str_append(buf, &pos, max_len, "扫描中...");
        return;
    }
    if (s_lib_cnt == 0u) {
        str_append(buf, &pos, max_len, "无可用音效");
        return;
    }
    if (s_lib_sel <= 0 || (uint32_t)s_lib_sel > s_lib_cnt) {
        str_append(buf, &pos, max_len, "原厂默认");
    } else {
        str_append_u32(buf, &pos, max_len, (uint32_t)s_lib_sel);
        str_append(buf, &pos, max_len, "/");
        str_append_u32(buf, &pos, max_len, s_lib_cnt);
        str_append(buf, &pos, max_len, " ");
        str_append(buf, &pos, max_len, sfx_display_for_idx((uint32_t)(s_lib_sel - 1)));
    }
}

static void sfx_act_scan_lib(void *ctx) {
    (void)ctx;
    uint32_t n = sfx_scan_library();
    if (s_api) {
        s_api->ui_invalidate();
        if (n > 0u) {
            char msg[40]; uint32_t p = 0u; msg[0] = '\0';
            str_append(msg, &p, sizeof(msg), "已扫描到 ");
            str_append_u32(msg, &p, sizeof(msg), n);
            str_append(msg, &p, sizeof(msg), " 个音效");
            s_api->ui_toast(msg, 1600u);
        } else {
            s_api->ui_toast("卡内SFX目录没有音效文件", 1800u);
        }
    }
}

static void sfx_act_apply_lib(void *ctx) {
    (void)ctx;
    uint32_t slot = selected_slot_id();
    if (!s_lib_scanned) (void)sfx_scan_library();
    if (s_lib_sel <= 0 || (uint32_t)s_lib_sel > s_lib_cnt) {
        if (!s_slot_has_custom[slot] && s_slot_bind[slot][0] == '\0') {
            sfx_release_all_preview_slots();
            if (s_api) s_api->ui_toast("当前已是原厂默认", 1300u);
            return;
        }
        /* 恢复当前项目为原厂并清除绑定 */
        int had_buf = (s_slot_pcm_ptr[slot] != 0);
        s_slot_bind[slot][0] = '\0';
        s_slot_mask &= ~(1u << slot);
        s_slot_has_custom[slot] = 0u;
        sfx_sync_slot_hw(slot);
        if (had_buf) sfx_wait_dma_idle(120u);
        sfx_pool_free_slot(slot);
        sfx_release_all_preview_slots();
        sfx_persist_slot_bind(slot);
        sfx_persist_now(1);
        if (s_api) {
            s_api->ui_invalidate();
            s_api->ui_toast("已恢复原厂默认", 1400u);
        }
        return;
    }

    const char *fname = s_lib_names[s_lib_sel - 1];
    int rc = sfx_load_named_sd(slot, fname);
    if (rc == 0) {
        sfx_strcpy_lim(s_slot_bind[slot], SFX_LIB_NAME_MAX, fname);
        s_slot_mask |= (1u << slot);
        s_auto_load = 1; /* 保存后自动开启开机加载 */
        sfx_release_all_preview_slots();
        sfx_persist_slot_bind(slot);
        sfx_persist_now(1);
    }
    if (s_api) {
        s_api->ui_invalidate();
        if (rc == 0) {
            if (s_mute_focus && is_focus_beep_slot(slot))
                s_api->ui_toast("已保存(当前对焦静音中)", 1600u);
            else
                s_api->ui_toast("已保存并生效", 1400u);
        }
        else if (rc == -6)
            s_api->ui_toast("音频超过3秒无法加载", 1800u);
        else if (rc == -5)
            s_api->ui_toast("音效内存空间不足", 1600u);
        else if (rc == -10)
            s_api->ui_toast("未找到音效，请刷新音效库", 1600u);
        else
            s_api->ui_toast("格式不支持，请用电脑工具箱导入", 1800u);
    }
}

static void sfx_fmt_pool_status(void *ctx, char *buf, uint32_t max_len) {
    (void)ctx;
    uint32_t pos = 0u;
    if (max_len < 8u) return;
    buf[0] = '\0';
    str_append_u32(buf, &pos, max_len, sfx_custom_count());
    str_append(buf, &pos, max_len, "项 ");
    str_append_u32(buf, &pos, max_len, (sfx_used_bytes() + 1023u) / 1024u);
    str_append(buf, &pos, max_len, "K");
    if (sfx_has_heap()) {
        S5HeapStats st;
        s_api->heap_get_stats(&st);
        if (st.pool_size > 0u) {
            str_append(buf, &pos, max_len, st.backend == S5_HEAP_BACKEND_OFFICIAL ? " D" : " C");
            str_append_u32(buf, &pos, max_len, st.pool_size / (1024u * 1024u));
            str_append(buf, &pos, max_len, "M");
        }
    }
}

static void sfx_fmt_slot_state(void *ctx, char *buf, uint32_t max_len) {
    (void)ctx;
    uint32_t pos = 0u;
    uint32_t slot = selected_slot_id();
    if (max_len < 8u) return;
    buf[0] = '\0';
    if (s_mute_focus && is_focus_beep_slot(slot)) {
        str_append(buf, &pos, max_len, "已静音");
    } else if (s_slot_has_custom[slot] && s_slot_bind[slot][0] != '\0') {
        str_append(buf, &pos, max_len, sfx_display_for_name(s_slot_bind[slot]));
    } else if (s_slot_has_custom[slot]) {
        str_append(buf, &pos, max_len, "自定义音效");
    } else if (s_slot_bind[slot][0] != '\0') {
        str_append(buf, &pos, max_len, "原厂(未加载)");
    } else {
        str_append(buf, &pos, max_len, "原厂默认");
    }
}

static void sfx_act_load_all(void *ctx) {
    (void)ctx;
    uint32_t too_large = 0u;
    if (!s_lib_scanned) (void)sfx_scan_library();
    uint32_t n = sfx_reload_all_bound(&too_large);
    if (n > 0u)
        sfx_persist_now(1);
    if (s_api) {
        s_api->ui_invalidate();
        if (n > 0u && too_large > 0u)
            s_api->ui_toast("已加载部分(有音频超3秒)", 1800u);
        else if (n == 0u && too_large > 0u)
            s_api->ui_toast("音频超过3秒无法加载", 1800u);
        else
            s_api->ui_toast(n > 0u ? "已按当前绑定重载全部音效" : "暂无已保存的自定义音效", 1600u);
    }
}

static void sfx_act_restore_all(void *ctx) {
    (void)ctx;
    s_mute_focus = 0;
    s_auto_load  = 0;
    s_slot_mask  = 0u;
    for (uint32_t i = 0u; i < SFX_SLOT_COUNT; ++i) {
        s_slot_bind[i][0] = '\0';
        sfx_persist_slot_bind(i);
    }
    s_lib_sel = 0;
    sfx_restore_all_stock_ram(1);
    sfx_persist_now(1);
    if (s_api) {
        s_api->ui_invalidate();
        s_api->ui_toast("全部声音已恢复原厂", 1600u);
    }
}

static void sfx_act_preview_lib(void *ctx) {
    (void)ctx;
    uint32_t slot = selected_slot_id();
    if (!s_lib_scanned) (void)sfx_scan_library();
    audio_play_fn play = (audio_play_fn)(uintptr_t)(VA_AUDIO_PLAY | 1u);
    volatile S5SoundEntry *tbl = (volatile S5SoundEntry *)(uintptr_t)VA_SOUND_TABLE;

    if (s_lib_sel <= 0 || (uint32_t)s_lib_sel > s_lib_cnt) {
        /* 试听目标项目的原厂默认声音（不改动已保存配置） */
        if (!s_slot_has_custom[slot] && !(s_mute_focus && is_focus_beep_slot(slot))) {
            sfx_note_dma_play(tbl[slot].size);
            play(slot, SFX_PREVIEW_VOL_HIGH);
        } else {
            uint32_t pslot = sfx_pick_preview_slot(slot);
            if (pslot == 0xFFu) {
                if (s_api) s_api->ui_toast("备用声道已占满，无法试听", 1600u);
                return;
            }
            sfx_wait_dma_idle(120u);
            tbl[pslot] = s_stock_tbl[slot];
            sfx_clean_entry(pslot);
            sfx_note_dma_play(tbl[pslot].size);
            play(pslot, SFX_PREVIEW_VOL_HIGH);
        }
        if (s_api) s_api->ui_toast("正在试听原厂默认", 1200u);
        return;
    }

    /* 使用未绑定的备用声道无损试听备选音效，不覆盖已保存配置 */
    uint32_t pslot = sfx_pick_preview_slot(slot);
    if (pslot == 0xFFu) {
        if (s_api) s_api->ui_toast("备用声道已占满，无法试听", 1600u);
        return;
    }
    const char *fname = s_lib_names[s_lib_sel - 1];
    int rc = sfx_load_named_sd(pslot, fname);
    if (rc == 0) {
        s_slot_has_custom[pslot] = 0u; /* 试听缓存不计入已自定义项 */
        sfx_note_dma_play(tbl[pslot].size);
        play(pslot, SFX_PREVIEW_VOL_HIGH);
        if (s_api) s_api->ui_toast("正在试听备选音效", 1200u);
    } else if (s_api) {
        if (rc == -6)
            s_api->ui_toast("音频超过3秒无法试听", 1600u);
        else if (rc == -5)
            s_api->ui_toast("音效内存空间不足", 1600u);
        else
            s_api->ui_toast("试听失败，请刷新音效库", 1600u);
    }
}

/* ============================================================================
 * Plugin Entry Point
 * ============================================================================ */

static S5CoreApi s_api_store;
static uint8_t   s_boot_hydrate_pending = 0u;

static void sfx_boot_hydrate_cb(void *ctx) {
    (void)ctx;
    s_boot_hydrate_pending = 0u;
    if (s_unloading || !s_api) return;
    (void)sfx_scan_library();
    if (s_auto_load)
        (void)sfx_reload_all_bound(0);
    sfx_sync_lib_sel_to_slot(selected_slot_id());
    if (s_api && s_api->ui_is_open && s_api->ui_is_open())
        s_api->ui_invalidate();
}

static void sfx_on_config_ready(const S5PluginCtx *ctx) {
    (void)ctx;
    if (s_unloading || !s_api) return;
    if (!s_boot_hydrate_pending) {
        if (s_api->sched_post_deferred &&
            s_api->sched_post_deferred(0u, S5_SCHED_PRIO_LOW, sfx_boot_hydrate_cb, 0) == 0) {
            s_boot_hydrate_pending = 1u;
        } else {
            sfx_boot_hydrate_cb(0);
        }
    }
}

static int sfx_on_register(const S5PluginCtx *ctx) {
    if (s5_plugin_bind_api(ctx, &s_api_store) != 0)
        return -1;
    const S5CoreApi *api = &s_api_store;
    s_api = api;
    s_kv  = api->kv_open_self();
    s_unloading = 0u;
    s_boot_hydrate_pending = 0u;

    /* 1. Snapshot stock 28-slot sound table (silence & PCM allocated lazily via Core DRAM heap) */
    sfx_snapshot_stock();

    /* 2. Register Luminol UI tab FIRST so UI failure never leaves mutated 0x06E35100 sound slots! */
    S5UiHandle l1 = s_api->ui_add_l1_tab("提示音", FOURCC_SFX);
    if (l1 < 0) return -10;

    S5UiHandle l2_lib = s_api->ui_add_l2_tab(l1, "音效替换");
    if (l2_lib < 0) return -15;

    static const S5UiItemSpec lib_items[6] = {
        {
            .plugin_fourcc = FOURCC_SFX, .item_id = 20u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "目标项目",
            .enum_labels = SLOT_ENUM_LABELS, .enum_count = SFX_SLOT_COUNT,
            .ctx = &s_sel_order, .get_val = sfx_get_i32, .set_val = sfx_set_sel_slot,
        },
        {
            .plugin_fourcc = FOURCC_SFX, .item_id = 21u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "当前生效",
            .format_val = sfx_fmt_slot_state,
        },
        {
            .plugin_fourcc = FOURCC_SFX, .item_id = 22u, .kind = S5_UI_INT,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "备选音效",
            .int_min = 0, .int_max = (int16_t)SFX_LIB_MAX, .int_step = 1, .int_fast_step = 1,
            .get_val = sfx_get_lib_sel, .set_val = sfx_set_lib_sel, .format_val = sfx_fmt_lib_sel,
        },
        {
            .plugin_fourcc = FOURCC_SFX, .item_id = 24u, .kind = S5_UI_ACTION,
            .label = "试听备选",
            .on_action = sfx_act_preview_lib,
        },
        {
            .plugin_fourcc = FOURCC_SFX, .item_id = 23u, .kind = S5_UI_ACTION,
            .label = "保存生效",
            .on_action = sfx_act_apply_lib,
        },
        {
            .plugin_fourcc = FOURCC_SFX, .item_id = 25u, .kind = S5_UI_ACTION,
            .label = "刷新音效库",
            .on_action = sfx_act_scan_lib,
        },
    };
    for (uint32_t i = 0u; i < 6u; ++i) {
        if (s_api->ui_register_item(l2_lib, &lib_items[i]) < 0)
            return -16;
    }

    S5UiHandle l2_global = s_api->ui_add_l2_tab(l1, "全局设置");
    if (l2_global < 0) return -11;

    static const S5UiItemSpec global_items[5] = {
        {
            .plugin_fourcc = FOURCC_SFX, .item_id = 1u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "对焦音静音",
            .ctx = &s_mute_focus, .get_val = sfx_get_i32, .set_val = sfx_set_mute_focus,
        },
        {
            .plugin_fourcc = FOURCC_SFX, .item_id = 2u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "开机自动加载",
            .ctx = &s_auto_load, .get_val = sfx_get_i32, .set_val = sfx_set_auto_load,
        },
        {
            .plugin_fourcc = FOURCC_SFX, .item_id = 3u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "内存占用",
            .format_val = sfx_fmt_pool_status,
        },
        {
            .plugin_fourcc = FOURCC_SFX, .item_id = 4u, .kind = S5_UI_ACTION,
            .label = "重载全部音效",
            .on_action = sfx_act_load_all,
        },
        {
            .plugin_fourcc = FOURCC_SFX, .item_id = 5u, .kind = S5_UI_ACTION,
            .label = "恢复全部原厂",
            .on_action = sfx_act_restore_all,
        },
    };
    for (uint32_t i = 0u; i < 5u; ++i) {
        if (s_api->ui_register_item(l2_global, &global_items[i]) < 0)
            return -12;
    }

    /* 3. Restore pure-RAM persisted flags from unified A/B KV AFTER UI registration succeeds
     *    (warm-reboot dram_sleep teardown runs cleanly via Core ABI v3 on_deinit(S5_DEINIT_POWER_OFF)). */
    if (s_kv != S5_KV_INVALID_HANDLE) {
        int32_t v = 0;
        if (api->kv_get_i32(s_kv, "_ui.1", &v) == S5_KV_OK)
            s_mute_focus = v ? 1 : 0;
        if (api->kv_get_i32(s_kv, "_ui.2", &v) == S5_KV_OK)
            s_auto_load = v ? 1 : 0;
        uint32_t saved_mask = 0u;
        if (api->kv_get_u32(s_kv, "slots", &saved_mask) == S5_KV_OK)
            s_slot_mask = saved_mask & ((1u << SFX_SLOT_COUNT) - 1u);
        for (uint32_t id = 0u; id < SFX_SLOT_COUNT; ++id) {
            s_slot_bind[id][0] = '\0';
            if (api->kv_get_str) {
                char key[4];
                sfx_kv_bind_key(id, key);
                uint32_t out_len = 0u;
                if (api->kv_get_str(s_kv, key, s_slot_bind[id], SFX_LIB_NAME_MAX, &out_len) != S5_KV_OK) {
                    s_slot_bind[id][0] = '\0';
                }
            }
        }
        if (s_mute_focus) {
            for (uint32_t id = 1u; id <= 3u; ++id)
                sfx_sync_slot_hw(id);
        }
    }

    s_api->trace_push('S');
    s_api->log_str("S5VER1:sfx:2.3.1\n");
    return 0;
}

static void sfx_deinit_v3(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx;
    s_unloading = 1u;
    s_boot_hydrate_pending = 0u;
    sfx_restore_all_stock_ram(reason == S5_DEINIT_UNLOAD ? 1 : 0);
}

static const S5PluginDesc g_sfx_desc = {
    .magic           = S5_PLUGIN_DESC_MAGIC,
    .abi_major       = S5_PLUGIN_ABI_MAJOR,
    .name            = "sfx",
    .flags           = S5_PLG_FLAG_NONE,
    .on_register     = sfx_on_register,
    .on_config_ready = sfx_on_config_ready,
    .on_deinit       = sfx_deinit_v3,
};

__attribute__((section(".text.s5_plugin_entry")))
const S5PluginDesc *s5_plugin_entry(void) {
    return &g_sfx_desc;
}
