/* Luminol 菜单快捷唤起插件：menukey.s5p（严格 FAT32 8.3 命名，适配 Luminol ABI v3）
 *
 * 功能目标：
 *   向 Luminol「全局设置 -> 按键映射」注册独立的「唤起 Luminol 菜单」动作，
 *   用户可自由绑定实体键或双键组合，在取景界面一键直接打开 Luminol 主菜单，
 *   无需再进入「MENU -> 设置 -> 其他 -> Luminol」。
 *
 * 安全设计：
 *   - 零固件 Hook、零 libc 依赖、纯内存快启（< 1 ms）、静态 .bss < 64 B；
 *   - 默认未绑定（零按键冲突），在机内「全局设置 -> 按键映射」通过预设或按键学习自由设定；
 *   - 通过 S5SchedSvc::post_deferred 延迟一帧打开菜单，避免触发键事件穿透进菜单；
 *   - 完整支持热卸载（S5_DEINIT_UNLOAD 自动注销动作）与安全关机（S5_DEINIT_POWER_OFF）。
 */

#include <stddef.h>
#include <stdint.h>
#include "s5_plugin_abi.h"

#define FOURCC_MKEY 0x59454B4Du /* "MKEY" */

static const S5SysSvc   *s_sys   = 0;
static const S5SchedSvc *s_sched = 0;
static const S5UiSvc    *s_ui    = 0;
static const S5KeySvc   *s_key   = 0;

static volatile uint8_t  s_deinit      = 0u;
static S5KeyHandle       s_act_open    = S5_KEY_INVALID_HANDLE;

static void mkey_deferred_open(void *ctx) {
    (void)ctx;
    if (s_deinit || !s_ui || !s_ui->open) return;
    if (s_ui->is_open && s_ui->is_open()) return;
    s_ui->open(S5_UI_PAGE_ROOT);
}

static int mkey_on_action(void *ctx, const S5KeyEvent *ev) {
    (void)ctx;
    (void)ev;
    if (s_deinit || !s_ui || !s_ui->open || !s_sched || !s_sched->post_deferred) {
        return S5_KEY_PASS;
    }
    if (s_ui->is_open && s_ui->is_open()) {
        return S5_KEY_PASS;
    }
    (void)s_sched->post_deferred(0u, S5_SCHED_PRIO_HIGH, mkey_deferred_open, 0);
    return S5_KEY_CONSUME;
}

static int menukey_on_register(const S5PluginCtx *ctx) {
    if (!ctx || !ctx->query_service) return -1;

    s_sys   = (const S5SysSvc *)ctx->query_service(S5_SVC_SYS, 1u);
    s_sched = (const S5SchedSvc *)ctx->query_service(S5_SVC_SCHED, 1u);
    s_ui    = (const S5UiSvc *)ctx->query_service(S5_SVC_UI, 1u);
    s_key   = (const S5KeySvc *)ctx->query_service(S5_SVC_KEY, 1u);

    if (!s_ui || !s_sched || !s_key || !s_key->register_action) return -2;

    s_deinit   = 0u;
    s_act_open = S5_KEY_INVALID_HANDLE;

    static const S5KeyActionSpec act_spec = {
        .plugin_fourcc   = FOURCC_MKEY,
        .action_id       = 1u,
        .long_press_ms   = 0u,
        .label           = "唤起 Luminol 菜单",
        .default_key_id  = 0u,
        .default_hold_id = 0u,
        .scope_mask      = S5_KEY_SCOPE_LIVEVIEW,
        .ev_mask         = S5_KEY_EV_PRESS,
        .priority        = 10,
        .ctx             = 0,
        .on_action       = mkey_on_action,
    };

    s_act_open = s_key->register_action(&act_spec);
    if (s_act_open == S5_KEY_INVALID_HANDLE) return -3;

    if (s_sys && s_sys->log_str) {
        s_sys->log_str("S5VER1:menukey:1.0.0\n");
    }
    return 0;
}

static void menukey_on_config_ready(const S5PluginCtx *ctx) {
    (void)ctx;
}

static void menukey_on_deinit(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx;
    s_deinit = 1u;
    __asm__ volatile("dsb sy" ::: "memory");

    if (reason == S5_DEINIT_UNLOAD) {
        if (s_key && s_key->unregister_action && s_act_open != S5_KEY_INVALID_HANDLE) {
            (void)s_key->unregister_action(s_act_open);
            s_act_open = S5_KEY_INVALID_HANDLE;
        }
        if (s_sys && s_sys->yield_ms) {
            s_sys->yield_ms(5u);
        }
    }
}

static const S5PluginDesc g_menukey_desc = {
    .magic           = S5_PLUGIN_DESC_MAGIC,
    .abi_major       = S5_PLUGIN_ABI_MAJOR,
    .name            = "menukey",
    .flags           = S5_PLG_FLAG_NONE,
    .on_register     = menukey_on_register,
    .on_config_ready = menukey_on_config_ready,
    .on_deinit       = menukey_on_deinit,
};

__attribute__((section(".text.s5_plugin_entry")))
const S5PluginDesc *s5_plugin_entry(void) {
    return &g_menukey_desc;
}
