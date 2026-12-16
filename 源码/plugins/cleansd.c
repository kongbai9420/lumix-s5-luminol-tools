/* 安全清卡插件：cleansd.s5p（严格 FAT32 8.3 命名，适配 Luminol 原生 ABI v3.1）
 *
 * 功能目标：
 *   快速清空松下 DC-S5 / S5D 卡槽 1（A:\）或卡槽 2（B:\）中的照片与视频文件，
 *   同时 100% 保留 S5_DK.BIN、MODS\、LUT\、SOUNDS\、NET\ 及所有插件配置，
 *   避免使用机内「格式化」功能误删插件与 LUT。
 *
 * 核心安全与工程设计：
 *   1. 严格白名单：仅扫描 <A|B>:\DCIM 与（可选）<A|B>:\PRIVATE\PANA_GRP、PRIVATE\AVCHD，
 *      绝不触碰 SD 卡根目录、MODS\、LUT\ 等系统与插件目录。
 *   2. 零死锁异步删除：dir_list() 回调内仅做纯内存路径收集（遵循 fs_io_lock 红线），
 *      实际 file_unlink() 通过 S5SchedSvc::post_deferred 分批执行（每次最多 8 个文件），
 *      不卡顿菜单、不触发看门狗，支持随时中止。
 *   3. 防误删多重保护：
 *      - 卡槽 1 / 卡槽 2 独立操作入口；
 *      - 执行前弹出原生双按钮确认框，默认焦点在「取消」；
 *      - 默认跳过相机内手动加锁保护的照片（S5_DIR_ATTR_RDONLY）。
 *   4. 缓存刷新提示：清理完成后弹出软重启确认框，重启后相机自动刷新回放缩略图数据库。
 *   5. 轻量与合规：零 libc 外部依赖、纯内存快启（< 1 ms）、静态 .bss 约 10.5 KiB、
 *      单函数栈深 < 512 B，完整支持热卸载与安全关机（POWER_OFF）。
 */

#include <stddef.h>
#include <stdint.h>
#include "s5_plugin_abi.h"

#define FOURCC_CLSD            0x44534C43u /* 插件命名空间标识 "CLSD" */

#define CLSD_MAX_PATH          128u        /* 单条路径最大长度 */
#define CLSD_DIR_QUEUE_MAX     48u         /* 待扫描目录队列上限 */
#define CLSD_FILE_BATCH_MAX    32u         /* 单次枚举收集的文件批次上限 */
#define CLSD_UNLINK_PER_TICK   8u          /* 每个调度周期最多删除文件数 */
#define CLSD_TICK_DELAY_MS     20u         /* 调度周期延迟（毫秒） */
#define CLSD_MAX_RESCAN_PASSES 512u        /* 单目录最大分批重扫轮次（支持 16,000+ 文件） */

enum {
    CLSD_IDLE    = 0u, /* 空闲就绪 */
    CLSD_RUNNING = 1u, /* 正在清理 */
    CLSD_DONE    = 2u, /* 清理完成 */
    CLSD_ABORTED = 3u, /* 用户手动中止 */
    CLSD_ERROR   = 4u, /* 发生错误 */
};

/* --- Luminol 核心服务指针（on_register 阶段一次性查询） --- */
static const S5SysSvc   *s_sys   = 0;
static const S5SchedSvc *s_sched = 0;
static const S5FsSvc    *s_fs    = 0;
static const S5UiSvc    *s_ui    = 0;

/* --- 可持久化用户配置 --- */
static int32_t           s_skip_protected = 1; /* 1 = 跳过加锁保护文件 (S5_DIR_ATTR_RDONLY) */
static int32_t           s_clean_private  = 1; /* 1 = 同步清理 PRIVATE\PANA_GRP 与 AVCHD */

/* --- 运行时状态（约 10.5 KiB 静态 .bss，无需动态堆分配） --- */
static volatile uint8_t  s_deinit         = 0u;
static volatile uint8_t  s_cancel_req     = 0u;
static uint8_t           s_state          = CLSD_IDLE;
static uint8_t           s_active_drv     = 0u; /* 0 = 卡槽1 ('A'), 1 = 卡槽2 ('B') */
static uint8_t           s_pending_drv    = 0u;

static uint32_t          s_deleted_cnt    = 0u;
static uint32_t          s_skipped_cnt    = 0u;
static uint32_t          s_failed_cnt     = 0u;
static uint32_t          s_rescan_passes  = 0u;
static uint32_t          s_batch_deleted  = 0u;
static uint32_t          s_pass_skipped   = 0u;
static uint8_t           s_is_rescan      = 0u;

static char              s_dir_queue[CLSD_DIR_QUEUE_MAX][CLSD_MAX_PATH];
static uint32_t          s_dir_cnt        = 0u;

static char              s_file_batch[CLSD_FILE_BATCH_MAX][CLSD_MAX_PATH];
static uint32_t          s_batch_cnt      = 0u;
static uint32_t          s_batch_idx      = 0u;
static uint8_t           s_batch_overflow = 0u;
static char              s_cur_dir[CLSD_MAX_PATH];

/* ============================================================================
 * 零 libc 依赖字符串工具函数
 * ============================================================================ */

static uint32_t clsd_strlen(const char *s) {
    uint32_t n = 0u;
    if (!s) return 0u;
    while (s[n] != '\0') ++n;
    return n;
}

static void clsd_strcpy(char *dst, uint32_t cap, const char *src) {
    if (!dst || cap == 0u) return;
    uint32_t i = 0u;
    if (src) {
        while (src[i] != '\0' && i + 1u < cap) {
            dst[i] = src[i];
            ++i;
        }
    }
    dst[i] = '\0';
}

static void clsd_append(char *dst, uint32_t *pos, uint32_t cap, const char *src) {
    if (!dst || !pos || !src || *pos >= cap) return;
    while (*src != '\0' && (*pos) + 1u < cap) {
        dst[(*pos)++] = *src++;
    }
    dst[*pos] = '\0';
}

static void clsd_append_u32(char *dst, uint32_t *pos, uint32_t cap, uint32_t v) {
    char tmp[12];
    uint32_t n = 0u;
    if (v == 0u) {
        tmp[n++] = '0';
    } else {
        while (v > 0u && n < sizeof(tmp)) {
            tmp[n++] = (char)('0' + (v % 10u));
            v /= 10u;
        }
    }
    while (n > 0u && (*pos) + 1u < cap) {
        dst[(*pos)++] = tmp[--n];
    }
    if (*pos < cap) dst[*pos] = '\0';
}

static int clsd_join_path(char *dst, uint32_t cap, const char *dir, const char *name) {
    uint32_t dlen = clsd_strlen(dir);
    uint32_t nlen = clsd_strlen(name);
    if (dlen == 0u || nlen == 0u) return 0;
    uint32_t need_sep = (dir[dlen - 1u] != '\\') ? 1u : 0u;
    if (dlen + need_sep + nlen + 1u > cap) return 0;
    uint32_t pos = 0u;
    clsd_append(dst, &pos, cap, dir);
    if (need_sep) clsd_append(dst, &pos, cap, "\\");
    clsd_append(dst, &pos, cap, name);
    return 1;
}

static int clsd_is_dot_entry(const char *name) {
    if (!name || name[0] == '\0') return 1;
    if (name[0] == '.' && name[1] == '\0') return 1;
    if (name[0] == '.' && name[1] == '.' && name[2] == '\0') return 1;
    return 0;
}

static void clsd_ui_refresh(void) {
    /* 仅在菜单打开时触发界面重绘，遵循 UI 卫生规范 */
    if (s_ui && s_ui->is_open && s_ui->invalidate && s_ui->is_open()) {
        s_ui->invalidate();
    }
}

/* ============================================================================
 * 目录遍历与分批删除状态机
 * ============================================================================ */

static int clsd_push_dir(const char *path) {
    if (!path || path[0] == '\0' || s_dir_cnt >= CLSD_DIR_QUEUE_MAX) return 0;
    clsd_strcpy(s_dir_queue[s_dir_cnt], CLSD_MAX_PATH, path);
    ++s_dir_cnt;
    return 1;
}

/* dir_list() 回调函数：仅允许纯内存操作，严禁在回调内调用任何 s_fs->* 接口 */
static int clsd_enum_cb(const S5DirEntry *entry, void *ctx) {
    (void)ctx;
    if (s_deinit || s_cancel_req || !entry) return 0;
    if (clsd_is_dot_entry(entry->name)) return 1;
    if ((entry->attr & (S5_DIR_ATTR_VOLUME | S5_DIR_ATTR_SYSTEM)) != 0u) return 1;

    if ((entry->attr & S5_DIR_ATTR_DIR) != 0u) {
        if (!s_is_rescan) {
            char sub[CLSD_MAX_PATH];
            if (clsd_join_path(sub, sizeof(sub), s_cur_dir, entry->name)) {
                (void)clsd_push_dir(sub);
            }
        }
        return 1;
    }

    if (s_skip_protected && (entry->attr & S5_DIR_ATTR_RDONLY) != 0u) {
        ++s_pass_skipped;
        return 1;
    }

    if (s_batch_cnt >= CLSD_FILE_BATCH_MAX) {
        s_batch_overflow = 1u;
        return 0; /* 批次已满，先返回执行删除，随后再重扫当前目录 */
    }

    if (clsd_join_path(s_file_batch[s_batch_cnt], CLSD_MAX_PATH, s_cur_dir, entry->name)) {
        ++s_batch_cnt;
    } else {
        ++s_pass_skipped;
    }
    return 1;
}

static void clsd_on_reboot_dialog(void *ctx, int32_t btn_idx) {
    (void)ctx;
    if (s_deinit) return;
    if (btn_idx == 1 && s_sys && s_sys->hw_cold_reboot) {
        s_sys->hw_cold_reboot();
    }
}

static void clsd_finish(uint8_t final_state) {
    s_state = final_state;
    s_dir_cnt = 0u;
    s_batch_cnt = 0u;
    s_batch_idx = 0u;
    s_batch_overflow = 0u;
    clsd_ui_refresh();

    if (s_deinit || !s_ui) return;

    if (final_state == CLSD_ABORTED) {
        if (s_ui->toast) s_ui->toast("已中止清理", 2000u);
        return;
    }
    if (final_state == CLSD_ERROR) {
        if (s_ui->toast) s_ui->toast("清理失败: 缺少FS接口或无卡", 2500u);
        return;
    }

    /* 拼接完成统计信息 */
    static char msg[S5_UI_DIALOG_MSG_MAX];
    uint32_t pos = 0u;
    clsd_append(msg, &pos, sizeof(msg), "已删除 ");
    clsd_append_u32(msg, &pos, sizeof(msg), s_deleted_cnt);
    clsd_append(msg, &pos, sizeof(msg), " 个文件");
    if (s_skipped_cnt > 0u) {
        clsd_append(msg, &pos, sizeof(msg), "，跳过 ");
        clsd_append_u32(msg, &pos, sizeof(msg), s_skipped_cnt);
    }
    if (s_failed_cnt > 0u) {
        clsd_append(msg, &pos, sizeof(msg), "，失败 ");
        clsd_append_u32(msg, &pos, sizeof(msg), s_failed_cnt);
    }

    if (s_deleted_cnt > 0u && s_ui->show_dialog && s_sys && s_sys->hw_cold_reboot) {
        clsd_append(msg, &pos, sizeof(msg), "\n插件与LUT已保留。建议立即重启\n以刷新相机回放缩略图缓存。");
        static const S5UiDialogSpec dlg = {
            .title       = "安全清卡完成",
            .message     = msg,
            .btn_left    = "稍后",
            .btn_right   = "立即重启",
            .default_btn = 1u,
            .on_result   = clsd_on_reboot_dialog,
        };
        (void)s_ui->show_dialog(&dlg);
    } else if (s_ui->toast) {
        s_ui->toast(s_deleted_cnt == 0u ? "媒体目录为空，无需清理" : msg, 2500u);
    }
}

static void clsd_worker_step(void *ctx) {
    (void)ctx;
    if (s_deinit) return;
    if (s_state != CLSD_RUNNING) return;
    if (s_cancel_req) {
        clsd_finish(CLSD_ABORTED);
        return;
    }
    if (!s_fs || !s_fs->dir_list || !s_fs->unlink || !s_sched || !s_sched->post_deferred) {
        clsd_finish(CLSD_ERROR);
        return;
    }

    /* 阶段一：从当前批次中每次最多删除 CLSD_UNLINK_PER_TICK 个文件 */
    if (s_batch_idx < s_batch_cnt) {
        uint32_t done_this_tick = 0u;
        while (s_batch_idx < s_batch_cnt && done_this_tick < CLSD_UNLINK_PER_TICK) {
            if (s_deinit || s_cancel_req) break;
            int rc = s_fs->unlink(s_file_batch[s_batch_idx]);
            if (rc == 0) {
                ++s_deleted_cnt;
                ++s_batch_deleted;
            } else {
                ++s_failed_cnt;
            }
            ++s_batch_idx;
            ++done_this_tick;
        }
        clsd_ui_refresh();

        if (s_batch_idx >= s_batch_cnt) {
            s_batch_cnt = 0u;
            s_batch_idx = 0u;
            /* 仅当批次溢出且本批至少成功删除 1 个文件时才重扫，杜绝死循环 */
            if (s_batch_overflow && s_batch_deleted > 0u && s_rescan_passes < CLSD_MAX_RESCAN_PASSES) {
                ++s_rescan_passes;
                s_is_rescan = 1u;
                (void)clsd_push_dir(s_cur_dir);
            } else {
                s_skipped_cnt += s_pass_skipped;
                s_is_rescan = 0u;
            }
            s_batch_overflow = 0u;
            s_batch_deleted  = 0u;
            s_pass_skipped   = 0u;
        }

        if (s_sched->post_deferred(CLSD_TICK_DELAY_MS, S5_SCHED_PRIO_LOW, clsd_worker_step, 0) != 0) {
            clsd_finish(CLSD_ERROR);
        }
        return;
    }

    /* 阶段二：弹出下一个待扫描目录并收集下一批文件/子目录 */
    if (s_dir_cnt == 0u) {
        clsd_finish(CLSD_DONE);
        return;
    }

    --s_dir_cnt;
    clsd_strcpy(s_cur_dir, sizeof(s_cur_dir), s_dir_queue[s_dir_cnt]);
    s_batch_cnt      = 0u;
    s_batch_idx      = 0u;
    s_batch_overflow = 0u;
    s_batch_deleted  = 0u;
    s_pass_skipped   = 0u;

    (void)s_fs->dir_list(s_cur_dir, clsd_enum_cb, 0);
    if (s_batch_cnt == 0u) {
        s_skipped_cnt += s_pass_skipped;
        s_pass_skipped = 0u;
        s_is_rescan    = 0u;
    }

    if (s_sched->post_deferred(CLSD_TICK_DELAY_MS, S5_SCHED_PRIO_LOW, clsd_worker_step, 0) != 0) {
        clsd_finish(CLSD_ERROR);
    }
}

static int clsd_probe_cb(const S5DirEntry *entry, void *ctx) {
    (void)entry;
    (void)ctx;
    return 0; /* 仅探测目录是否存在，命中首项即停 */
}

static int clsd_dir_accessible(const char *path) {
    if (!s_fs || !s_fs->dir_list || !path) return 0;
    return (s_fs->dir_list(path, clsd_probe_cb, 0) >= 0) ? 1 : 0;
}

static void clsd_start_clean(uint8_t drv) {
    if (s_deinit || s_state == CLSD_RUNNING) return;
    if (!s_fs || !s_fs->dir_list || !s_fs->unlink ||
        !s_sched || !s_sched->post_deferred) {
        clsd_finish(CLSD_ERROR);
        return;
    }

    s_active_drv     = drv;
    s_cancel_req     = 0u;
    s_deleted_cnt    = 0u;
    s_skipped_cnt    = 0u;
    s_failed_cnt     = 0u;
    s_rescan_passes  = 0u;
    s_batch_deleted  = 0u;
    s_pass_skipped   = 0u;
    s_is_rescan      = 0u;
    s_dir_cnt        = 0u;
    s_batch_cnt      = 0u;
    s_batch_idx      = 0u;
    s_batch_overflow = 0u;

    const char *dcim_path  = (drv == 0u) ? "A:\\DCIM"             : "B:\\DCIM";
    const char *pana_path  = (drv == 0u) ? "A:\\PRIVATE\\PANA_GRP" : "B:\\PRIVATE\\PANA_GRP";
    const char *avchd_path = (drv == 0u) ? "A:\\PRIVATE\\AVCHD"    : "B:\\PRIVATE\\AVCHD";

    if (clsd_dir_accessible(dcim_path)) {
        (void)clsd_push_dir(dcim_path);
    }
    if (s_clean_private) {
        if (clsd_dir_accessible(pana_path))  (void)clsd_push_dir(pana_path);
        if (clsd_dir_accessible(avchd_path)) (void)clsd_push_dir(avchd_path);
    }

    if (s_dir_cnt == 0u) {
        if (s_ui && s_ui->toast) {
            s_ui->toast(drv == 0u ? "卡槽1未发现DCIM目录" : "卡槽2未发现DCIM目录", 2000u);
        }
        return;
    }

    s_state = CLSD_RUNNING;
    clsd_ui_refresh();
    if (s_ui && s_ui->toast) {
        s_ui->toast(drv == 0u ? "开始清理卡槽1媒体..." : "开始清理卡槽2媒体...", 1500u);
    }
    if (s_sched->post_deferred(CLSD_TICK_DELAY_MS, S5_SCHED_PRIO_LOW, clsd_worker_step, 0) != 0) {
        clsd_finish(CLSD_ERROR);
    }
}

/* ============================================================================
 * 菜单交互回调
 * ============================================================================ */

static void clsd_on_confirm_dialog(void *ctx, int32_t btn_idx) {
    (void)ctx;
    if (s_deinit) return;
    if (btn_idx == 1) {
        clsd_start_clean(s_pending_drv);
    }
}

static void clsd_request_clean(uint8_t drv) {
    if (s_deinit || !s_ui) return;
    if (s_state == CLSD_RUNNING) {
        if (s_ui->toast) s_ui->toast("正在清理中，请稍候", 1500u);
        return;
    }
    s_pending_drv = drv;

    if (s_ui->show_dialog) {
        static const S5UiDialogSpec dlg_a = {
            .title       = "确认清空卡槽1媒体？",
            .message     = "将删除 A:\\DCIM 照片与视频\n保留 MODS 插件与 LUT 文件\n删除后无法恢复！",
            .btn_left    = "取消",
            .btn_right   = "确认清理",
            .default_btn = 0u,
            .on_result   = clsd_on_confirm_dialog,
        };
        static const S5UiDialogSpec dlg_b = {
            .title       = "确认清空卡槽2媒体？",
            .message     = "将删除 B:\\DCIM 照片与视频\n保留 MODS 插件与 LUT 文件\n删除后无法恢复！",
            .btn_left    = "取消",
            .btn_right   = "确认清理",
            .default_btn = 0u,
            .on_result   = clsd_on_confirm_dialog,
        };
        (void)s_ui->show_dialog(drv == 0u ? &dlg_a : &dlg_b);
    }
}

static void on_clean_slot1(void *ctx) { (void)ctx; clsd_request_clean(0u); }
static void on_clean_slot2(void *ctx) { (void)ctx; clsd_request_clean(1u); }

static void on_abort_clean(void *ctx) {
    (void)ctx;
    if (s_state == CLSD_RUNNING) {
        s_cancel_req = 1u;
    }
}

static int is_abort_visible(void *ctx) {
    (void)ctx;
    return (s_state == CLSD_RUNNING) ? 1 : 0;
}

static int32_t get_skip_protected(void *ctx) { (void)ctx; return s_skip_protected; }
static void    set_skip_protected(void *ctx, int32_t v) { (void)ctx; s_skip_protected = v ? 1 : 0; }

static int32_t get_clean_private(void *ctx) { (void)ctx; return s_clean_private; }
static void    set_clean_private(void *ctx, int32_t v) { (void)ctx; s_clean_private = v ? 1 : 0; }

static void format_status(void *ctx, char *buf, uint32_t max_len) {
    (void)ctx;
    uint32_t pos = 0u;
    if (s_state == CLSD_IDLE) {
        clsd_strcpy(buf, max_len, "就绪 (保留插件/LUT)");
    } else if (s_state == CLSD_RUNNING) {
        clsd_append(buf, &pos, max_len, s_active_drv == 0u ? "清理A: 已删 " : "清理B: 已删 ");
        clsd_append_u32(buf, &pos, max_len, s_deleted_cnt);
    } else if (s_state == CLSD_DONE) {
        clsd_append(buf, &pos, max_len, "完成 删");
        clsd_append_u32(buf, &pos, max_len, s_deleted_cnt);
        if (s_skipped_cnt > 0u) {
            clsd_append(buf, &pos, max_len, " 跳");
            clsd_append_u32(buf, &pos, max_len, s_skipped_cnt);
        }
    } else if (s_state == CLSD_ABORTED) {
        clsd_append(buf, &pos, max_len, "已中止 删");
        clsd_append_u32(buf, &pos, max_len, s_deleted_cnt);
    } else {
        clsd_strcpy(buf, max_len, "错误");
    }
}

/* ============================================================================
 * Luminol 插件 ABI v3 生命周期入口
 * ============================================================================ */

static int cleansd_on_register(const S5PluginCtx *ctx) {
    if (!ctx || !ctx->query_service) return -1;

    s_sys   = (const S5SysSvc *)ctx->query_service(S5_SVC_SYS, 1u);
    s_sched = (const S5SchedSvc *)ctx->query_service(S5_SVC_SCHED, 1u);
    s_fs    = (const S5FsSvc *)ctx->query_service(S5_SVC_FS, 1u);
    s_ui    = (const S5UiSvc *)ctx->query_service(S5_SVC_UI, 1u);

    if (!s_ui || !s_fs || !s_sched) return -2;

    /* 校验文件系统服务是否包含 v2 扩展（unlink） */
    if (s_fs->struct_size < (uint32_t)(offsetof(S5FsSvc, unlink) + sizeof(s_fs->unlink))) {
        return -3;
    }

    s_deinit     = 0u;
    s_cancel_req = 0u;
    s_state      = CLSD_IDLE;

    S5UiHandle tab = s_ui->add_l1_tab("安全清卡", FOURCC_CLSD);
    if (tab < 0) return -4;

    static const S5UiItemSpec it_status = {
        .plugin_fourcc = FOURCC_CLSD, .item_id = 1u, .kind = S5_UI_INFO,
        .flags         = S5_UI_FLAG_LIVE, .refresh_ms = 250u,
        .label         = "当前状态",
        .format_val    = format_status,
    };
    static const S5UiItemSpec it_slot1 = {
        .plugin_fourcc = FOURCC_CLSD, .item_id = 2u, .kind = S5_UI_ACTION,
        .label         = "清空卡槽1照片视频",
        .on_action     = on_clean_slot1,
    };
    static const S5UiItemSpec it_slot2 = {
        .plugin_fourcc = FOURCC_CLSD, .item_id = 3u, .kind = S5_UI_ACTION,
        .label         = "清空卡槽2照片视频",
        .on_action     = on_clean_slot2,
    };
    static const S5UiItemSpec it_abort = {
        .plugin_fourcc = FOURCC_CLSD, .item_id = 4u, .kind = S5_UI_ACTION,
        .label         = "中止当前清理",
        .on_action     = on_abort_clean,
        .is_visible    = is_abort_visible,
    };
    static const S5UiItemSpec it_prot = {
        .plugin_fourcc = FOURCC_CLSD, .item_id = 5u, .kind = S5_UI_TOGGLE,
        .flags         = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
        .label         = "跳过加锁保护文件",
        .get_val       = get_skip_protected,
        .set_val       = set_skip_protected,
    };
    static const S5UiItemSpec it_priv = {
        .plugin_fourcc = FOURCC_CLSD, .item_id = 6u, .kind = S5_UI_TOGGLE,
        .flags         = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
        .label         = "同步清理PRIVATE缓存",
        .get_val       = get_clean_private,
        .set_val       = set_clean_private,
    };

    if (s_ui->register_item(tab, &it_status) < 0) return -10;
    if (s_ui->register_item(tab, &it_slot1)  < 0) return -11;
    if (s_ui->register_item(tab, &it_slot2)  < 0) return -12;
    if (s_ui->register_item(tab, &it_abort)  < 0) return -13;
    if (s_ui->register_item(tab, &it_prot)   < 0) return -14;
    if (s_ui->register_item(tab, &it_priv)   < 0) return -15;

    if (s_sys && s_sys->log_str) {
        s_sys->log_str("S5VER1:cleansd:1.1.0\n");
    }
    return 0;
}

static void cleansd_on_config_ready(const S5PluginCtx *ctx) {
    (void)ctx;
    /* 纯内存：开机不执行任何 SD 扫描，由用户在菜单中手动触发 */
}

static void cleansd_on_deinit(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx;
    s_deinit     = 1u;
    s_cancel_req = 1u;
    s_state      = CLSD_IDLE;
    __asm__ volatile("dsb sy" ::: "memory");

    if (reason == S5_DEINIT_UNLOAD && s_sys && s_sys->yield_ms) {
        s_sys->yield_ms(10u);
    }
}

static const S5PluginDesc g_cleansd_desc = {
    .magic           = S5_PLUGIN_DESC_MAGIC,
    .abi_major       = S5_PLUGIN_ABI_MAJOR,
    .name            = "cleansd",
    .flags           = S5_PLG_FLAG_NONE,
    .on_register     = cleansd_on_register,
    .on_config_ready = cleansd_on_config_ready,
    .on_deinit       = cleansd_on_deinit,
};

__attribute__((section(".text.s5_plugin_entry")))
const S5PluginDesc *s5_plugin_entry(void) {
    return &g_cleansd_desc;
}
