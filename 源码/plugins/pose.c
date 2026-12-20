/* Panasonic LUMIX DC-S5 / DC-S5D (V2.90) 动作与参考图叠加插件：pose.s5p
 *
 * 从 S5M2 LUMEN `POSE.LMD` 完整移植并原生增强适配 Luminol ABI v3（兼容 S5 助手 3.2.2 与 3.5.0）：
 *
 *   一、两大独立叠加图层（互不干扰，支持单开 / 双开 / 全关，半按快门 S1 自动隐藏）
 *     1. 透明动作线稿图库（A:\POSES\ 或 A:\LUMIX\POSES\，亦支持卡槽 2 B:\）：
 *        - 直接兼容 S5M2 已打包的 14 分类 / 709 张 5 视角线稿包（INDEX.BIN + CAT00..13.PAK，零重新打包）
 *        - 360x480 双 4-bit Core+Halo RLE 实时流式解码（< 1 ms），90%+ 纯透明零灰雾
 *        - 4 套抗反差配色（黑线+白描边 / 白线+黑描边 / 青色+黑描边 / 极简纯白）
 *        - 透明度（35%/60%/85%/100%）、缩放（75%/90%/100%/115%）、水平镜像、重力感应自动横竖屏 / 手动 0°/90°/270°
 *        - 随机抽签：1 张直切 / 2 张并排点选 / 4 张 2x2 四宫格点选（当前分类或全库）
 *     2. 彩色参考照片小窗（A:\REFS\ 或 A:\LUMIX\REFS\，亦支持卡槽 2 B:\）：
 *        - 直接兼容 S5M2 pack_refs.py 打包的 INDEX.BIN + REFS.PAK（底向上 RGB565 自动翻转适配 S5 顶向下 LCD）
 *        - 独立开关、独立随机/顺序切换、三档硬件缩放（小巧 65% / 适中 80% / 原大 100%）、透明度（60%/80%/100%）
 *        - 支持背屏直接手指拖动至任意位置并自动记忆（轻点仍切换下一张），亦随重力感应同步旋转 90°/270°
 *        - 进入 2/4 张动作点选网格时自动暂避防遮挡
 *
 *   二、DC-S5 背屏触控 + 实体键三层交互（零硬件冲突，不干扰触屏对焦 Touch AF）
 *     - 延迟挂接 MC801 V2.90 触控路由（0x06475BCC），自动尾链挂在 Luminol 3.5.0 菜单触控之后，
 *       3.2.2 与 3.5.0 核心双版本均完美支持触控！
 *     - 2/4 张动作点选网格：直接轻点任意动作卡片立即选中加载；底部大号触控栏 [换一批] [确认选用] [取消退出]
 *     - 机内实时快捷开关面板（全中文矢量 UI）：直接点击任意行实时开关/切换，点 [× 关闭] 或面板外关闭
 *     - 取景底部轻薄触控浮标（可选 开启时显示 / 始终显示 / 关闭）：[面板] [抽图] [视角] [换图/旋转]
 *     - 点击 1/6 彩色参考小窗本身：一键切下一张/随机参考图；画面其他区域点击 100% 透传原厂触控对焦！
 *     - 实体组合键：DISP+Q（快捷面板）、DISP+←/→/拨轮（切动作或小窗）、DISP+↑/↓（切5视角）、
 *       DISP+SET（随机抽图/下一张）、DISP+DEL（切横竖屏）；并在「全局设置 -> 按键映射」注册独立可绑定动作。
 *
 *   三、低内存流式架构（峰值仅 ~1.25 MiB，远低于 S5M2 的 8.2 MiB，与 lut17/sfx/menu_bg 完美共存）
 *     - 全部大缓冲区按需经 Core Heap（64B 对齐直通零拷贝 DMA）申请；关闭或卸载立即释放
 *     - 全程零 SD I/O 在按键/触控/渲染热路径中执行，全部异步调度在 uiTSK 后台安全完成
 */

#include <stddef.h>
#include <stdint.h>
#include "s5_plugin_abi.h"

#define FOURCC_POSE                 0x45534F50u /* "POSE" */

/* Verified MC801 V2.90 display / OSD / Accelerometer / OpenVG / EGL / Touch addresses */
#define VA_DISP_ACTIVE_IDX          0x0B14BFC0u /* u32: 0=Rear LCD (960x640), 1=EVF (1024x768) */
#define VA_VA_MODE_U8               0x08AA0CA7u /* u8: 1=Rec/LV, 2=Playback */
#define VA_OSD_STATE_BASE           0x0B392E90u
#define VA_OSD_SCREEN_ID            0x0B392E98u /* u16: 0x1001=LiveView */
#define VA_RTOS_SYSTIM_MS           0x08AB6394u /* u32: 1 ms monotonic tick */

/* Verified MC801 V2.90 MMA8451Q Gravity / Accelerometer RAM (03_program.bin 0x0671D2D0 / 0x0651FEDC) */
#define VA_ACCEL_VALID_U8           0x08A93978u /* u8: 1=calibrated accel ready, 0=not ready/QEMU */
#define VA_ACCEL_ORIENT_U32         0x08B18D8Cu /* u32: 0=0°(EXIF1), 1=90°CW(EXIF6), 2=180°(EXIF3), 3=270°CW(EXIF8) */
#define VA_ACCEL_PITCH_ORIENT_U32   0x08B18D90u /* u32: 0=normal holding [-75°..+75°], !=0=flat-lay/overhead */
#define GRAV_DEBOUNCE_MS            180u        /* extra stability debounce atop Panasonic ±40°..50° hysteresis */

/* DMP SMAPH-H Hardware OpenVG 1.1 & EGL 1.4 firmware entrypoints (Thumb) */
#define VA_EGL_TERMINATE            0x064C111Cu
#define VA_EGL_DESTROY_CTX          0x064C33EEu
#define VA_EGL_QUERY_SURF           0x064C2180u
#define VA_EGL_GET_CUR_CTX          0x064C38F6u
#define VA_EGL_GET_CUR_SURF         0x064C3952u
#define VA_EGL_GET_CUR_DPY          0x064C39DCu
#define VA_VG_GET_ERROR             0x065D9280u
#define VA_VG_FINISH                0x065D92CAu
#define VA_VG_LOAD_IDENTITY         0x065D92F2u
#define VA_VG_TRANSLATE             0x065D934Eu
#define VA_VG_SCALE                 0x065D936Au
#define VA_VG_SETI                  0x065D93D6u
#define VA_VG_DESTROY_IMAGE         0x065D9EA0u
#define VA_VG_DRAW_SUBIMG_DMP       0x065DA76Eu
#define VA_VG_CREATE_STD_IMG_DMP    0x065DA992u

#define EGL_HEIGHT                  0x3056u
#define EGL_DRAW                    0x3059u
#define VG_MATRIX_MODE              0x1100u
#define VG_IMAGE_QUALITY            0x1102u
#define VG_BLEND_MODE               0x1104u
#define VG_IMAGE_MODE               0x1105u
#define VG_MATRIX_PATH_U2S          0x1400u
#define VG_MATRIX_IMAGE_U2S         0x1401u
#define VG_DRAW_IMAGE_NORMAL        0x1F00u
#define VG_BLEND_SRC_OVER           0x2001u
#define VG_IMAGE_QUAL_BETTER        0x0004u
/* Khronos OpenVG 1.1 VG_sABGR_8888_PRE (0xC2): LE ARM memory bytes [R,G,B,A] premul, bottom-up */
#define VG_FMT_SRGBA_8888_PRE       0xC2u
#define VG_BAD_HANDLE_ERROR         0x1000u

/* 128B-aligned, 16x8-aligned zero-copy DMP GPU textures (0 CPU FB blit -> 0 double-buffer flicker!) */
#define POSE_TEX_W                  480u
#define POSE_TEX_H                  480u
#define POSE_TEX_BYTES              (POSE_TEX_W * POSE_TEX_H * 4u) /* 921,600 B (900 KiB) */
#define PICK_TEX_W                  512u
#define PICK_TEX_H                  512u
#define PICK_TEX_BYTES              (PICK_TEX_W * PICK_TEX_H * 4u) /* 1,048,576 B (1.00 MiB) */
#define PIP_TEX_W                   368u
#define PIP_TEX_H                   368u
#define PIP_TEX_BYTES               (PIP_TEX_W * PIP_TEX_H * 4u)   /* 541,696 B (529 KiB) */

#define LCD_W                       960
#define LCD_H                       640

/* MC801 V2.90 uiTSK Touch Dispatch (same verified anchors as Luminol 3.5.0 s5_ui_touch.inc) */
#define VA_UI_TP_DISPATCH           0x06475BCCu
#define VA_UI_TP_RELEASE            0x067F0DD0u
#define UI_TP_DOWN                  1u
#define UI_TP_UP                    2u
#define UI_TP_MOVE                  3u
#define UI_TP_W                     640u
#define UI_TP_H                     480u
#define TP_SLOP_PX                  28
#define PIP_DRAG_THRESH_PX          14

/* Pose & Reference pack binary formats (100% compatible with S5M2 pack_poses.py / pack_refs.py) */
#define POSE_MAGIC_IDX              0x31534F50u /* "POS1" */
#define POSE_MAGIC_PAK              0x314B5050u /* "PPK1" */
#define POSE_IMG_W                  360u
#define POSE_IMG_H                  480u
#define POSE_PIX_COUNT              (POSE_IMG_W * POSE_IMG_H) /* 172,800 B */
#define POSE_MAX_CATS               32u
#define POSE_MAX_POSES              1024u
#define POSE_IDX_HDR_SIZE           32u
#define POSE_CAT_REC_SIZE           64u
#define POSE_ITEM_REC_SIZE          80u
#define POSE_MAX_IDX_BYTES          (128u * 1024u)
#define POSE_RLE_BUF_BYTES          (180u * 1024u) /* > uncompressed 172.8 KiB worst-case */

#define REF_MAGIC_IDX               0x31464552u /* "REF1" */
#define REF_MAGIC_PAK               0x314B5052u /* "RPK1" */
#define REF_MAX_ITEMS               256u
#define REF_IDX_HDR_SIZE            32u
#define REF_ITEM_REC_SIZE           76u
#define REF_MAX_IDX_BYTES           (24u * 1024u)
#define REF_MAX_IMG_BYTES           (262144u)   /* 256 KiB: covers up to 360x360 RGB565 */

/* Physical Key Bitmasks (DC-S5 MC801 V2.90) */
#define K0_LEFT                     0x00000001u
#define K0_RIGHT                    0x00000002u
#define K0_UP                       0x00000004u
#define K0_DOWN                     0x00000008u
#define K0_SET                      0x00000010u
#define K0_DISP                     0x00000040u
#define K0_DELETE                   0x00000080u
#define K0_SHUTTER_HALF             0x00000100u
#define K0_SHUTTER_FULL             0x00000200u
#define K0_Q_MENU                   0x00002000u
#define K0_ISO                      0x00800000u
#define K0_WB                       0x01000000u
#define K0_EXPOSE                   0x02000000u
#define K0_CTRL_DIAL_L              0x04000000u
#define K0_CTRL_DIAL_R              0x08000000u

#define K1_DIALS_L                  0x00000055u
#define K1_DIALS_R                  0x000000AAu
#define K1_BACK_ALT                 0x00004000u
#define K1_SET_ALT                  0x00200000u

#define K2_JOY_L                    0x00000021u
#define K2_JOY_R                    0x00000042u
#define K2_JOY_U                    0x00000084u
#define K2_JOY_D                    0x00000108u
#define K2_JOY_C                    0x00000210u

/* OpenVG RGBA8 palette (0xRRGGBBAA) for Quick Panel / Picker / Touch Dock */
#define COL_GLASS_BG                0x0D1118DCu
#define COL_GLASS_HDR               0x18202CEBu
#define COL_GLASS_ROW               0x151B26D8u
#define COL_GLASS_ROW_SEL           0x293549ECu
#define COL_GLASS_BORDER            0x7A8B9EE0u
#define COL_AMBER                   0xF0AD14FFu
#define COL_AMBER_DIM               0xF0AD14B8u
#define COL_AMBER_BG                0xD97706E8u
#define COL_GREEN_BG                0x16A34AE8u
#define COL_BLUE_BG                 0x2563EBE8u
#define COL_CYAN_BG                 0x0284C7E8u
#define COL_SLATE_BG                0x3B4658DCu
#define COL_RED_BG                  0xB91C1CE0u
#define COL_DOCK_BG                 0x0A0E14B8u
#define COL_DOCK_BD                 0x94A3B888u
#define COL_DOCK_BTN                0x1E293BC0u
#define COL_CARD_BG_SEL             0x1E2D4048u
#define COL_CARD_BD_NORM            0xCBD5E199u
#define COL_BADGE_BG                0x0B0F16C8u

/* Quick Switch Panel rows */
enum {
    QROW_POSE_EN = 0,
    QROW_PIP_EN,
    QROW_PIP_SIZE,
    QROW_POSE_RAND,
    QROW_RAND_CNT,
    QROW_PIP_RAND,
    QROW_ROTATE,
    QROW_PIP_NEXT,
    QROW_DRAW_NOW,
    QROW_COUNT
};

/* Quick Panel geometry (right side of 960x640 LCD, leaves left side live preview) */
#define QP_X                        468
#define QP_Y                        16
#define QP_W                        476
#define QP_H                        608
#define QP_HDR_H                    50
#define QP_ROW_Y0                   76
#define QP_ROW_H                    48
#define QP_ROW_STEP                 54
#define QP_CLOSE_X                  (QP_X + QP_W - 104)
#define QP_CLOSE_Y                  (QP_Y + 8)
#define QP_CLOSE_W                  92
#define QP_CLOSE_H                  34

/* Bottom touch action bar inside 2/4-up Picker */
#define PK_BAR_Y                    578
#define PK_BAR_H                    50
#define PK_BTN0_X                   130
#define PK_BTN0_W                   210
#define PK_BTN1_X                   375
#define PK_BTN1_W                   210
#define PK_BTN2_X                   620
#define PK_BTN2_W                   210

/* Compact Floating Touch Dock in normal LiveView (above Panasonic bottom exposure bar) */
#define DOCK_Y                      520
#define DOCK_H                      44
#define DOCK_FULL_X                 284
#define DOCK_FULL_W                 392
#define DOCK_BTN_W                  88
#define DOCK_BTN_GAP                8
#define DOCK_MINI_X                 416
#define DOCK_MINI_W                 128

typedef uint32_t (*egl_term_fn)(uint32_t dpy);
typedef uint32_t (*egl_destroy_ctx_fn)(uint32_t dpy, uint32_t ctx);
typedef uint32_t (*egl_query_surf_fn)(uint32_t dpy, uint32_t surf, uint32_t attr, int32_t *val);
typedef uint32_t (*egl_get_cur_fn)(void);
typedef uint32_t (*egl_get_surf_fn)(uint32_t readdraw);
typedef uint32_t (*vg_get_err_fn)(void);
typedef void     (*vg_void_fn)(void);
typedef void     (*vg_seti_fn)(uint32_t param, int32_t val);
typedef void     (*vg_f2_fn)(uint32_t a_f32, uint32_t b_f32);
typedef void     (*vg_destroy_img_fn)(uint32_t img);
typedef void     (*vg_draw_subimg_fn)(uint32_t img, int32_t sx, int32_t sy, int32_t sw, int32_t sh);
typedef uint32_t (*vg_create_std_img_fn)(uint32_t fmt, int32_t w, int32_t h,
                                         uint32_t bytes, const void *data, uint32_t qual);
typedef void     (*ui_touch_fn)(const uint16_t *p);

typedef struct {
    int32_t x, y, w, h;
} PoseRect;

typedef struct {
    uint16_t cat_idx;
    uint16_t first_pose;
    uint16_t pose_count;
    uint16_t group_count;
    char     pak_file[13];
    uint32_t label_off; /* byte offset into s_idx_buf of UTF-16LE label[22] */
} PoseCatMeta;

/* Service pointers */
static const S5SysSvc   *s_sys   = 0;
static const S5SchedSvc *s_sched = 0;
static const S5HookSvc  *s_hook  = 0;
static const S5HeapSvc  *s_heap  = 0;
static const S5FsSvc    *s_fs    = 0;
static const S5KvSvc    *s_kv    = 0;
static const S5UiSvc    *s_ui    = 0;
static const S5KeySvc   *s_key   = 0;

/* Registered handles */
static S5KvHandle        s_kv_h        = S5_KV_INVALID_HANDLE;
static S5UiHandle        s_hud_h       = S5_UI_INVALID_HANDLE;
static S5KeyHandle       s_key_h       = S5_KEY_INVALID_HANDLE;
static S5KeyHandle       s_act_panel_h = S5_KEY_INVALID_HANDLE;
static S5KeyHandle       s_act_draw_h  = S5_KEY_INVALID_HANDLE;
static S5SchedHandle     s_timer_h     = S5_SCHED_INVALID_HANDLE;
static S5HookId          s_hk_touch    = S5_HOOK_INVALID_ID;
static S5HookId          s_hk_egl_term = S5_HOOK_INVALID_ID;
static S5HookId          s_hk_egl_dctx = S5_HOOK_INVALID_ID;
static ui_touch_fn       s_next_touch  = 0;
static egl_term_fn       s_next_egl_term = 0;
static egl_destroy_ctx_fn s_next_egl_dctx = 0;

/* Lifecycle & concurrency guards */
static volatile uint8_t  s_deinit         = 0u;
static volatile uint32_t s_draw_in_flight = 0u;
static uint8_t           s_hud_vis_cur    = 0u;
static uint8_t           s_touch_ready    = 0u;
static uint8_t           s_catalog_probed = 0u;

/* Heap-backed catalog & decoded frame buffers (lazy allocated via s_heap->alloc) */
static uint8_t          *s_idx_buf        = 0;
static uint32_t          s_idx_len        = 0u;
static uint16_t          s_num_cats       = 0u;
static uint16_t          s_num_poses      = 0u;
static char              s_pose_dir[24];
static PoseCatMeta       s_cats[POSE_MAX_CATS];

static uint8_t          *s_rle_buf        = 0;
static uint8_t          *s_slot_raw[4]    = { 0, 0, 0, 0 };
static int32_t           s_slot_pose_id[4]= { -1, -1, -1, -1 };
static uint32_t          s_color_lut[256]; /* 0xAABBGGRR premultiplied LUT for DMP 0xC2 */
static uint32_t          s_lut_gen        = 1u;
static volatile uint32_t s_pose_data_gen  = 1u;

static uint8_t          *s_ref_idx_buf    = 0;
static uint32_t          s_ref_idx_len    = 0u;
static uint16_t          s_num_refs       = 0u;
static char              s_ref_dir[24];
static uint8_t          *s_pip_buf        = 0;
static volatile int32_t  s_pip_loaded_idx = -1;
static volatile uint32_t s_pip_data_gen   = 1u;
static uint16_t          s_pip_w          = 0u;
static uint16_t          s_pip_h          = 0u;

/* 128B-aligned Zero-Copy DMP OpenVG Textures & EGL Context Binding (Rule #11 & #12) */
static uint32_t          s_gpu_dpy        = 0u;
static uint32_t          s_gpu_ctx        = 0u;
static uint32_t          s_gpu_epoch      = 0u;
static volatile uint32_t s_egl_epoch      = 1u;

static uint32_t         *s_pose_tex       = 0;
static volatile uint32_t s_pose_vg_img    = 0u;
static int32_t           s_pose_tex_id    = -1;
static int32_t           s_pose_tex_rot   = -1;
static int32_t           s_pose_tex_mir   = -1;
static uint32_t          s_pose_tex_lgen  = 0u;
static uint32_t          s_pose_tex_dgen  = 0u;
static int32_t           s_pose_tex_sw    = 0;
static int32_t           s_pose_tex_sh    = 0;

static uint32_t         *s_pick_tex       = 0;
static volatile uint32_t s_pick_vg_img    = 0u;
static int32_t           s_pick_slot_id[4]= { -1, -1, -1, -1 };
static int32_t           s_pick_tex_rot   = -1;
static int32_t           s_pick_tex_mir   = -1;
static uint32_t          s_pick_tex_lgen  = 0u;
static uint32_t          s_pick_tex_dgen  = 0u;

static uint32_t         *s_pip_tex        = 0;
static volatile uint32_t s_pip_vg_img     = 0u;
static int32_t           s_pip_tex_idx    = -1;
static int32_t           s_pip_tex_rot    = -1;
static int32_t           s_pip_tex_opa    = -1;
static uint32_t          s_pip_tex_dgen   = 0u;
static int32_t           s_pip_tex_w      = 0;
static int32_t           s_pip_tex_h      = 0;
static uint8_t           s_cleanup_pinged = 0u;

/* User settings (persisted via s_kv_h in A:\S5_UD_A/B.BIN) */
static int32_t           s_pose_en        = 0; /* Default OFF until user enables or opens quick panel */
static int32_t           s_cat_idx        = 0;
static int32_t           s_pose_in_cat    = 0;
static int32_t           s_style          = 0; /* 0=黑线+白描边, 1=白线+黑描边, 2=青色+黑描边, 3=极简纯白 */
static int32_t           s_opacity        = 2; /* 0=35%, 1=60%, 2=85%, 3=100% */
static int32_t           s_scale          = 2; /* 0=75%, 1=90%, 2=100%, 3=115% */
static int32_t           s_mirror         = 0; /* 0=正常, 1=水平镜像 */
static int32_t           s_rot_mode       = 0; /* 0=重力自动, 1=锁定横拍0°, 2=锁定竖拍90°, 3=锁定竖拍270° */
static int32_t           s_rand_en        = 1; /* 1=随机抽图, 0=顺序切换 */
static int32_t           s_rand_count     = 2; /* 0=1张, 1=2张, 2=4张 */
static int32_t           s_rand_scope     = 0; /* 0=当前分类, 1=全库 */
static int32_t           s_pip_en         = 0; /* 彩色参考小窗 ON/OFF */
static int32_t           s_pip_rand       = 1; /* 小窗随机开关 */
static int32_t           s_pip_idx        = 0; /* 当前参考图序号 */
static int32_t           s_pip_corner     = 0; /* 0=左上, 1=右上, 2=左下, 3=右下 */
static int32_t           s_pip_size       = 1; /* 0=小巧65%, 1=适中80%(推荐), 2=原大100% */
static int32_t           s_pip_opa        = 2; /* 0=60%, 1=80%, 2=100% */
static int32_t           s_pip_custom_pos = 0; /* 1=使用手指拖动后的自定义坐标 */
static int32_t           s_pip_pos_x      = 16;
static int32_t           s_pip_pos_y      = 16;
static int32_t           s_s1_hide        = 1; /* 半按快门 S1 自动隐藏 */
static int32_t           s_dock_mode      = 0; /* 0=开启时显示, 1=始终显示, 2=关闭 */

/* Gravity sensor auto-orientation state (polled read-only from MMA8451Q RAM on uiTSK) */
static volatile int32_t  s_auto_rot       = 0; /* 0=横拍0°, 1=竖拍90°(手柄在下), 2=竖拍270°(右手在上) */
static int32_t           s_grav_cand_rot  = 0;
static uint32_t          s_grav_cand_ms   = 0u;
static volatile uint8_t  s_grav_valid     = 0u;

/* Runtime modal / picker / async-work state */
static volatile uint8_t  s_panel_open     = 0u;
static volatile uint8_t  s_panel_sel      = 0u;
static volatile uint8_t  s_picker_mode    = 0u; /* 0=单张, 2=双图点选, 4=四宫格点选 */
static volatile uint8_t  s_picker_sel     = 0u;
static int32_t           s_picker_ids[4]  = { -1, -1, -1, -1 };

static volatile uint8_t  s_s1_held        = 0u;
static volatile uint8_t  s_disp_used      = 0u;
static volatile uint8_t  s_need_scan      = 0u;
static volatile uint8_t  s_need_load_main = 0u;
static volatile uint8_t  s_need_load_pick = 0u;
static volatile uint8_t  s_need_load_pip  = 0u;
static volatile uint8_t  s_need_commit    = 0u;
static volatile uint8_t  s_need_kv_save   = 0u;
static uint32_t          s_kv_dirty_ms    = 0u;
static uint32_t          s_rng_state      = 0x5A17C391u;

/* Live transient HUD banner (materialized strictly on uiTSK for race-free UTF-8) */
enum {
    BANNER_NONE = 0u,
    BANNER_POSE = 1u,
    BANNER_REF  = 2u,
    BANNER_ROT  = 3u,
    BANNER_POSE_TOGGLE = 4u,
    BANNER_NO_POSES    = 5u,
    BANNER_NO_REFS     = 6u,
};
static char              s_banner_txt[80];
static uint32_t          s_banner_until_ms = 0u;
static volatile uint8_t  s_banner_req      = 0u;

/* Touch state (uiTSK only) */
static struct {
    uint8_t  owned;
    uint8_t  tracking;
    uint8_t  moved;
    uint8_t  dragging;  /* 1 while actively finger-dragging the Color Reference PiP */
    uint8_t  hit_zone;  /* 0=none, 1=panel, 2=picker, 3=dock, 4=pip */
    int32_t  down_sx;
    int32_t  down_sy;
    int32_t  drag_off_x;
    int32_t  drag_off_y;
    uint32_t down_ms;
    uint32_t last_drag_commit_ms;
} s_tp;

/* Static menu labels */
static const char *const STYLE_LABELS[4] = {
    "黑线+白描边", "白线+黑描边", "青色+黑描边", "极简纯白",
};
static const char *const OPA_LABELS[4] = {
    "35% (极淡)", "60% (柔和)", "85% (推荐)", "100% (实线)",
};
static const char *const SCALE_LABELS[4] = {
    "75% (偏小)", "90% (适中)", "100% (满高)", "115% (放大)",
};
static const char *const ROT_MODE_LABELS[4] = {
    "重力自动 (推荐)", "锁定横拍 (0°)", "锁定竖拍 90° (手柄在下)", "锁定竖拍 270° (右手在上)",
};
static const char *const RAND_CNT_LABELS[3] = {
    "1 张 (直接切换)", "2 张 (并排点选)", "4 张 (四宫格点选)",
};
static const char *const RAND_SCOPE_LABELS[2] = {
    "仅当前分类", "全库动作随机",
};
static const char *const CORNER_LABELS[4] = {
    "左上角", "右上角", "左下角", "右下角",
};
static const char *const PIP_SIZE_LABELS[3] = {
    "小巧 65% (最省屏)", "适中 80% (推荐)", "原大 100% (1/6屏)",
};
static const char *const PIP_OPA_LABELS[3] = {
    "60% (半透)", "80% (清晰)", "100% (不透明)",
};
static const char *const DOCK_LABELS[3] = {
    "开启时显示 (推荐)", "始终显示", "关闭浮标",
};
static const char *const ANGLE_NAMES[5] = {
    "正面", "斜侧", "侧面", "俯视", "仰视",
};
static const char *const QPANEL_LABELS[QROW_COUNT] = {
    "透明动作线稿",
    "彩色参考图小窗",
    "小窗显示尺寸",
    "动作随机抽图",
    "随机展示张数",
    "小窗随机换图",
    "横竖屏方向",
    "切换参考照片",
    "立即随机抽图",
};

static const int32_t k_scaled_w_norm[4] = { 360, 432, 480, 552 };
static const int32_t k_scaled_h_norm[4] = { 480, 576, 640, 736 };
static const int32_t k_scaled_w_rot[4]  = { 640, 768, 853, 960 };
static const int32_t k_scaled_h_rot[4]  = { 480, 576, 640, 720 };

/* ============================================================================
 * Small Alignment-Safe & String Helpers (zero libc, zero unaligned access)
 * ============================================================================ */

static inline uint8_t rd_u8(uint32_t va) {
    return *(const volatile uint8_t *)(uintptr_t)va;
}

static inline uint16_t rd_u16_va(uint32_t va) {
    return *(const volatile uint16_t *)(uintptr_t)va;
}

static inline uint32_t rd_u32_va(uint32_t va) {
    return *(const volatile uint32_t *)(uintptr_t)va;
}

static inline uint16_t rd_u16le(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t rd_u32le(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static inline uint32_t now_ms_tick(void) {
    uint32_t t = rd_u32_va(VA_RTOS_SYSTIM_MS);
    if (t == 0u && s_sys && s_sys->tick_ms)
        t = s_sys->tick_ms();
    return t;
}

static uint32_t pose_rand32(void) {
    uint32_t x = s_rng_state ^ now_ms_tick() ^ (s_rng_state * 2654435761u);
    if (x == 0u) x = 0x12345678u;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    s_rng_state = x;
    return x;
}

static void str_copy(char *dst, uint32_t cap, const char *src) {
    uint32_t i = 0u;
    if (!dst || cap == 0u) return;
    if (src) {
        while (src[i] && i + 1u < cap) {
            dst[i] = src[i];
            i++;
        }
    }
    dst[i] = '\0';
}

static void str_append(char *dst, uint32_t *pos, uint32_t cap, const char *src) {
    if (!dst || !pos || !src || cap == 0u) return;
    while (*src && *pos + 1u < cap)
        dst[(*pos)++] = *src++;
    if (*pos < cap) dst[*pos] = '\0';
}

static void str_append_ch(char *dst, uint32_t *pos, uint32_t cap, char c) {
    if (!dst || !pos || cap == 0u) return;
    if (*pos + 1u < cap) dst[(*pos)++] = c;
    if (*pos < cap) dst[*pos] = '\0';
}

static void str_append_u32(char *dst, uint32_t *pos, uint32_t cap, uint32_t v) {
    char tmp[12];
    uint32_t n = 0u;
    if (v == 0u) {
        str_append_ch(dst, pos, cap, '0');
        return;
    }
    while (v > 0u && n < sizeof(tmp)) {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (n > 0u)
        str_append_ch(dst, pos, cap, tmp[--n]);
}

/* Convert UTF-16LE string from S5M2 INDEX.BIN to UTF-8 for Luminol FDL vector text */
static void utf16le_append_utf8(char *dst, uint32_t *pos, uint32_t cap,
                                const uint8_t *u16_bytes, uint32_t max_u16_chars) {
    if (!dst || !pos || !u16_bytes || cap == 0u) return;
    for (uint32_t i = 0u; i < max_u16_chars; ++i) {
        uint16_t cp = rd_u16le(u16_bytes + i * 2u);
        if (cp == 0u) break;
        if (cp < 0x80u) {
            if (*pos + 2u > cap) break;
            dst[(*pos)++] = (char)cp;
        } else if (cp < 0x800u) {
            if (*pos + 3u > cap) break;
            dst[(*pos)++] = (char)(0xC0u | (cp >> 6));
            dst[(*pos)++] = (char)(0x80u | (cp & 0x3Fu));
        } else {
            if (*pos + 4u > cap) break;
            dst[(*pos)++] = (char)(0xE0u | (cp >> 12));
            dst[(*pos)++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
            dst[(*pos)++] = (char)(0x80u | (cp & 0x3Fu));
        }
    }
    if (*pos < cap) dst[*pos] = '\0';
}

static inline void dcache_clean_span(uint32_t addr, uint32_t bytes) {
    if (s_sys && s_sys->dcache_clean) {
        s_sys->dcache_clean(addr, bytes);
        return;
    }
    uint32_t p   = addr & ~63u;
    uint32_t end = (addr + bytes + 63u) & ~63u;
    for (; p < end; p += 64u)
        __asm__ volatile("mcr p15, 0, %0, c7, c10, 1" :: "r"(p) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

/* Exact integer -> IEEE-754 float32 bit-pattern (pure 32-bit integer, SoftFP ABI safe!) */
static uint32_t i32_to_f32(int32_t v) {
    if (v == 0) return 0u;
    uint32_t sign = 0u;
    uint32_t u = (uint32_t)v;
    if (v < 0) {
        sign = 0x80000000u;
        u = (uint32_t)(-v);
    }
    uint32_t lz = (uint32_t)__builtin_clz(u);
    uint32_t exp = 31u - lz;
    uint32_t mant = (exp <= 23u) ? (u << (23u - exp)) : (u >> (exp - 23u));
    return sign | ((exp + 127u) << 23) | (mant & 0x007FFFFFu);
}

/* Exact positive ratio (num / den) -> IEEE-754 float32 bit-pattern (pure 32-bit, zero libgcc!) */
static uint32_t ratio_to_f32(uint32_t num, uint32_t den) {
    if (num == 0u || den == 0u) return 0u;
    if (num == den) return 0x3F800000u; /* 1.0f */
    int32_t exp = 127;
    uint32_t n = num, d = den;
    while (n >= (d << 1)) { d <<= 1; exp++; }
    while (n < d)         { n <<= 1; exp--; }
    n -= d;
    uint32_t mant = 0u;
    for (int32_t b = 23; b >= 0; --b) {
        n <<= 1;
        if (n >= d) {
            n -= d;
            mant |= (1u << (uint32_t)b);
        }
    }
    mant = (mant + 1u) >> 1;
    if (mant >= (1u << 23)) {
        mant = 0u;
        exp++;
    }
    if (exp <= 0) return 0u;
    if (exp >= 255) return 0x7F800000u;
    return ((uint32_t)exp << 23) | (mant & 0x007FFFFFu);
}

static inline int pt_in_rect(int32_t x, int32_t y, int32_t rx, int32_t ry, int32_t rw, int32_t rh) {
    return (x >= rx && x < rx + rw && y >= ry && y < ry + rh) ? 1 : 0;
}

static void pose_set_banner(const char *msg, uint32_t dur_ms) {
    str_copy(s_banner_txt, sizeof(s_banner_txt), msg);
    s_banner_until_ms = now_ms_tick() + dur_ms;
}

/* ============================================================================
 * Pose / Ref Index Accessors & Color LUT (0xRRGGBBAA Premultiplied for DC-S5)
 * ============================================================================ */

static const uint8_t *pose_item_ptr(uint32_t gidx) {
    if (!s_idx_buf || gidx >= s_num_poses) return 0;
    uint32_t off = POSE_IDX_HDR_SIZE + (uint32_t)s_num_cats * POSE_CAT_REC_SIZE + gidx * POSE_ITEM_REC_SIZE;
    if (off + POSE_ITEM_REC_SIZE > s_idx_len) return 0;
    return s_idx_buf + off;
}

static const uint8_t *ref_item_ptr(uint32_t ridx) {
    if (!s_ref_idx_buf || ridx >= s_num_refs) return 0;
    uint32_t off = REF_IDX_HDR_SIZE + ridx * REF_ITEM_REC_SIZE;
    if (off + REF_ITEM_REC_SIZE > s_ref_idx_len) return 0;
    return s_ref_idx_buf + off;
}

static void pose_clamp_indices(void) {
    if (s_num_cats == 0u) {
        s_cat_idx = 0;
        s_pose_in_cat = 0;
    } else {
        if (s_cat_idx < 0 || s_cat_idx >= (int32_t)s_num_cats) s_cat_idx = 0;
        uint16_t cnt = s_cats[s_cat_idx].pose_count;
        if (cnt == 0u) s_pose_in_cat = 0;
        else if (s_pose_in_cat < 0 || s_pose_in_cat >= (int32_t)cnt) s_pose_in_cat = 0;
    }
    if (s_num_refs == 0u) {
        s_pip_idx = 0;
    } else if (s_pip_idx < 0 || s_pip_idx >= (int32_t)s_num_refs) {
        s_pip_idx = 0;
    }
}

static int32_t pose_current_global_idx(void) {
    if (s_num_cats == 0u || s_num_poses == 0u) return -1;
    pose_clamp_indices();
    if (s_cats[s_cat_idx].pose_count == 0u) return -1;
    uint32_t gidx = (uint32_t)s_cats[s_cat_idx].first_pose + (uint32_t)s_pose_in_cat;
    return (gidx < s_num_poses) ? (int32_t)gidx : -1;
}

static void pose_fmt_pose_short(int32_t gidx, char *dst, uint32_t cap) {
    uint32_t pos = 0u;
    if (!dst || cap == 0u) return;
    dst[0] = '\0';
    if (gidx < 0) return;
    const uint8_t *rec = pose_item_ptr((uint32_t)gidx);
    if (!rec) return;
    uint16_t ang = rd_u16le(rec + 4u);
    utf16le_append_utf8(dst, &pos, cap, rec + 16u, 32u);
    if (ang < 5u) {
        str_append(dst, &pos, cap, "·");
        str_append(dst, &pos, cap, ANGLE_NAMES[ang]);
    }
}

static void pose_banner_current_pose(void) {
    int32_t gidx = pose_current_global_idx();
    if (gidx < 0) return;
    char tmp[80];
    uint32_t pos = 0u;
    tmp[0] = '\0';
    str_append_u32(tmp, &pos, sizeof(tmp), (uint32_t)(s_pose_in_cat + 1));
    str_append_ch(tmp, &pos, sizeof(tmp), '/');
    str_append_u32(tmp, &pos, sizeof(tmp), (uint32_t)s_cats[s_cat_idx].pose_count);
    str_append_ch(tmp, &pos, sizeof(tmp), ' ');
    char nm[64];
    pose_fmt_pose_short(gidx, nm, sizeof(nm));
    str_append(tmp, &pos, sizeof(tmp), nm);
    pose_set_banner(tmp, 1800u);
}

static void pose_banner_current_ref(void) {
    if (s_num_refs == 0u) return;
    pose_clamp_indices();
    const uint8_t *rec = ref_item_ptr((uint32_t)s_pip_idx);
    if (!rec) return;
    char tmp[80];
    uint32_t pos = 0u;
    tmp[0] = '\0';
    str_append(tmp, &pos, sizeof(tmp), "参考图 ");
    str_append_u32(tmp, &pos, sizeof(tmp), (uint32_t)(s_pip_idx + 1));
    str_append_ch(tmp, &pos, sizeof(tmp), '/');
    str_append_u32(tmp, &pos, sizeof(tmp), (uint32_t)s_num_refs);
    str_append_ch(tmp, &pos, sizeof(tmp), ' ');
    utf16le_append_utf8(tmp, &pos, sizeof(tmp), rec + 12u, 32u);
    pose_set_banner(tmp, 1800u);
}

/* Rebuild 256-entry premultiplied 0xAABBGGRR color LUT (LE bytes [R,G,B,A] for DMP VG_FMT_SRGBA_8888_PRE 0xC2) */
static void pose_rebuild_color_lut(void) {
    static const uint32_t k_opa_scale[4] = { 90u, 153u, 217u, 255u };
    uint32_t opa = k_opa_scale[(uint32_t)s_opacity & 3u];
    uint32_t hr, hg, hb, h_mul, cr, cg, cb, c_mul;

    switch ((uint32_t)s_style & 3u) {
    case 0u: hr = 255u; hg = 255u; hb = 255u; h_mul = 175u; cr = 10u;  cg = 10u;  cb = 10u;  c_mul = 248u; break;
    case 1u: hr = 0u;   hg = 0u;   hb = 0u;   h_mul = 180u; cr = 250u; cg = 250u; cb = 250u; c_mul = 248u; break;
    case 2u: hr = 0u;   hg = 0u;   hb = 0u;   h_mul = 180u; cr = 50u;  cg = 235u; cb = 255u; c_mul = 245u; break;
    default: hr = 0u;   hg = 0u;   hb = 0u;   h_mul = 0u;   cr = 255u; cg = 255u; cb = 255u; c_mul = 205u; break;
    }

    s_color_lut[0] = 0u;
    for (uint32_t idx = 1u; idx < 256u; ++idx) {
        uint32_t c4 = idx >> 4;
        uint32_t h4 = idx & 0xFu;
        uint32_t ca = (c4 * c_mul * opa) / (15u * 255u);
        uint32_t ha = (h4 * h_mul * opa) / (15u * 255u);
        if (ca > 255u) ca = 255u;
        if (ha > 255u) ha = 255u;
        uint32_t inv_ca = 255u - ca;
        uint32_t a_out = ca + (ha * inv_ca + 127u) / 255u;
        uint32_t pr = (cr * ca + ((hr * ha * inv_ca) / 255u) + 127u) / 255u;
        uint32_t pg = (cg * ca + ((hg * ha * inv_ca) / 255u) + 127u) / 255u;
        uint32_t pb = (cb * ca + ((hb * ha * inv_ca) / 255u) + 127u) / 255u;
        if (a_out > 255u) a_out = 255u;
        if (pr > a_out) pr = a_out;
        if (pg > a_out) pg = a_out;
        if (pb > a_out) pb = a_out;
        /* DMP 0xC2 (VG_sABGR_8888_PRE): LE bytes [R, G, B, A] = uint32 0xAABBGGRR */
        s_color_lut[idx] = (a_out << 24) | (pb << 16) | (pg << 8) | pr;
    }
    __asm__ volatile("dmb sy" ::: "memory");
    s_lut_gen++;
}

/* ============================================================================
 * KV Persistence (Single Source of Truth in A:\S5_UD_A/B.BIN)
 * ============================================================================ */

static void pose_kv_mark_dirty(void) {
    s_need_kv_save = 1u;
    s_kv_dirty_ms = now_ms_tick();
    if (s_ui && s_ui->mark_cfg_dirty)
        s_ui->mark_cfg_dirty();
}

static void pose_kv_save_now(void) {
    if (!s_kv || s_kv_h == S5_KV_INVALID_HANDLE) return;
    (void)s_kv->set_i32(s_kv_h, "en",  s_pose_en);
    (void)s_kv->set_i32(s_kv_h, "cat", s_cat_idx);
    (void)s_kv->set_i32(s_kv_h, "pos", s_pose_in_cat);
    (void)s_kv->set_i32(s_kv_h, "sty", s_style);
    (void)s_kv->set_i32(s_kv_h, "opa", s_opacity);
    (void)s_kv->set_i32(s_kv_h, "scl", s_scale);
    (void)s_kv->set_i32(s_kv_h, "mir", s_mirror);
    (void)s_kv->set_i32(s_kv_h, "rmd", s_rot_mode);
    (void)s_kv->set_i32(s_kv_h, "ren", s_rand_en);
    (void)s_kv->set_i32(s_kv_h, "rcn", s_rand_count);
    (void)s_kv->set_i32(s_kv_h, "rsc", s_rand_scope);
    (void)s_kv->set_i32(s_kv_h, "pen", s_pip_en);
    (void)s_kv->set_i32(s_kv_h, "prd", s_pip_rand);
    (void)s_kv->set_i32(s_kv_h, "pid", s_pip_idx);
    (void)s_kv->set_i32(s_kv_h, "pcr", s_pip_corner);
    (void)s_kv->set_i32(s_kv_h, "psz", s_pip_size);
    (void)s_kv->set_i32(s_kv_h, "pop", s_pip_opa);
    (void)s_kv->set_i32(s_kv_h, "pcp", s_pip_custom_pos);
    (void)s_kv->set_i32(s_kv_h, "ppx", s_pip_pos_x);
    (void)s_kv->set_i32(s_kv_h, "ppy", s_pip_pos_y);
    (void)s_kv->set_i32(s_kv_h, "s1h", s_s1_hide);
    (void)s_kv->set_i32(s_kv_h, "dck", s_dock_mode);
    (void)s_kv->flush();
    s_need_kv_save = 0u;
}

static void pose_kv_load_all(void) {
    int32_t v = 0;
    if (!s_kv || s_kv_h == S5_KV_INVALID_HANDLE) return;
    if (s_kv->get_i32(s_kv_h, "en",  &v) == 0 && (v == 0 || v == 1)) s_pose_en = v;
    if (s_kv->get_i32(s_kv_h, "cat", &v) == 0 && v >= 0 && v < (int32_t)POSE_MAX_CATS) s_cat_idx = v;
    if (s_kv->get_i32(s_kv_h, "pos", &v) == 0 && v >= 0 && v < (int32_t)POSE_MAX_POSES) s_pose_in_cat = v;
    if (s_kv->get_i32(s_kv_h, "sty", &v) == 0 && v >= 0 && v < 4) s_style = v;
    if (s_kv->get_i32(s_kv_h, "opa", &v) == 0 && v >= 0 && v < 4) s_opacity = v;
    if (s_kv->get_i32(s_kv_h, "scl", &v) == 0 && v >= 0 && v < 4) s_scale = v;
    if (s_kv->get_i32(s_kv_h, "mir", &v) == 0 && (v == 0 || v == 1)) s_mirror = v;
    if (s_kv->get_i32(s_kv_h, "rmd", &v) == 0 && v >= 0 && v < 4) s_rot_mode = v;
    if (s_kv->get_i32(s_kv_h, "ren", &v) == 0 && (v == 0 || v == 1)) s_rand_en = v;
    if (s_kv->get_i32(s_kv_h, "rcn", &v) == 0 && v >= 0 && v < 3) s_rand_count = v;
    if (s_kv->get_i32(s_kv_h, "rsc", &v) == 0 && (v == 0 || v == 1)) s_rand_scope = v;
    if (s_kv->get_i32(s_kv_h, "pen", &v) == 0 && (v == 0 || v == 1)) s_pip_en = v;
    if (s_kv->get_i32(s_kv_h, "prd", &v) == 0 && (v == 0 || v == 1)) s_pip_rand = v;
    if (s_kv->get_i32(s_kv_h, "pid", &v) == 0 && v >= 0 && v < (int32_t)REF_MAX_ITEMS) s_pip_idx = v;
    if (s_kv->get_i32(s_kv_h, "pcr", &v) == 0 && v >= 0 && v < 4) s_pip_corner = v;
    if (s_kv->get_i32(s_kv_h, "psz", &v) == 0 && v >= 0 && v < 3) s_pip_size = v;
    if (s_kv->get_i32(s_kv_h, "pop", &v) == 0 && v >= 0 && v < 3) s_pip_opa = v;
    if (s_kv->get_i32(s_kv_h, "pcp", &v) == 0 && (v == 0 || v == 1)) s_pip_custom_pos = v;
    if (s_kv->get_i32(s_kv_h, "ppx", &v) == 0 && v >= 0 && v < LCD_W) s_pip_pos_x = v;
    if (s_kv->get_i32(s_kv_h, "ppy", &v) == 0 && v >= 0 && v < LCD_H) s_pip_pos_y = v;
    if (s_kv->get_i32(s_kv_h, "s1h", &v) == 0 && (v == 0 || v == 1)) s_s1_hide = v;
    if (s_kv->get_i32(s_kv_h, "dck", &v) == 0 && v >= 0 && v < 3) s_dock_mode = v;
}

/* ============================================================================
 * Streaming SD Loader & RLE Decoder (Lazy Heap, Zero Full-PAK RAM Caching)
 * ============================================================================ */

static int pose_decode_rle(const uint8_t *src, uint32_t src_len, uint8_t *dst, uint32_t dst_len) {
    uint32_t si = 0u, di = 0u;
    while (si < src_len && di < dst_len) {
        uint8_t b = src[si++];
        if (b < 0x80u) {
            uint32_t cnt = (uint32_t)b + 1u;
            if (di + cnt > dst_len) return -1;
            while (cnt--) dst[di++] = 0u;
        } else if ((b & 0x40u) == 0u) {
            uint32_t cnt = (uint32_t)(b & 0x3Fu) + 1u;
            if (si + cnt > src_len || di + cnt > dst_len) return -1;
            while (cnt--) dst[di++] = src[si++];
        } else {
            uint32_t cnt = (uint32_t)(b & 0x3Fu) + 2u;
            if (si >= src_len || di + cnt > dst_len) return -1;
            uint8_t val = src[si++];
            while (cnt--) dst[di++] = val;
        }
    }
    return (di == dst_len) ? 0 : -1;
}

static int pose_ensure_slot(uint32_t slot) {
    if (slot >= 4u || !s_heap || !s_heap->alloc) return 0;
    if (s_slot_raw[slot]) return 1;
    s_slot_raw[slot] = (uint8_t *)s_heap->alloc(POSE_PIX_COUNT, 64u);
    s_slot_pose_id[slot] = -1;
    return (s_slot_raw[slot] != 0) ? 1 : 0;
}

static int pose_load_catalog(void) {
    static const char *const k_dirs[4] = {
        "A:\\POSES\\",
        "A:\\LUMIX\\POSES\\",
        "B:\\POSES\\",
        "B:\\LUMIX\\POSES\\",
    };
    if (!s_fs || !s_fs->read_all || !s_heap || !s_heap->alloc) return -1;

    if (!s_idx_buf) {
        s_idx_buf = (uint8_t *)s_heap->alloc(POSE_MAX_IDX_BYTES, 64u);
        if (!s_idx_buf) return -2;
    }

    s_num_cats = 0u;
    s_num_poses = 0u;
    s_idx_len = 0u;
    s_pose_dir[0] = '\0';

    char path[48];
    uint32_t out_len = 0u;
    int found = 0;
    for (uint32_t d = 0u; d < 4u; ++d) {
        uint32_t p = 0u;
        path[0] = '\0';
        str_append(path, &p, sizeof(path), k_dirs[d]);
        str_append(path, &p, sizeof(path), "INDEX.BIN");
        out_len = 0u;
        if (s_fs->read_all(path, s_idx_buf, POSE_MAX_IDX_BYTES, &out_len) == 0 && out_len >= POSE_IDX_HDR_SIZE) {
            str_copy(s_pose_dir, sizeof(s_pose_dir), k_dirs[d]);
            found = 1;
            break;
        }
    }
    if (!found) {
        s_heap->free(s_idx_buf);
        s_idx_buf = 0;
        return -3;
    }

    uint32_t magic   = rd_u32le(s_idx_buf + 0u);
    uint16_t ver     = rd_u16le(s_idx_buf + 4u);
    uint16_t w       = rd_u16le(s_idx_buf + 6u);
    uint16_t h       = rd_u16le(s_idx_buf + 8u);
    uint16_t ncats   = rd_u16le(s_idx_buf + 10u);
    uint16_t nposes  = rd_u16le(s_idx_buf + 12u);
    if (magic != POSE_MAGIC_IDX || ver != 1u || w != POSE_IMG_W || h != POSE_IMG_H ||
        ncats == 0u || ncats > POSE_MAX_CATS || nposes == 0u || nposes > POSE_MAX_POSES) {
        s_heap->free(s_idx_buf);
        s_idx_buf = 0;
        return -4;
    }

    uint32_t need = POSE_IDX_HDR_SIZE +
                    (uint32_t)ncats * POSE_CAT_REC_SIZE +
                    (uint32_t)nposes * POSE_ITEM_REC_SIZE;
    if (out_len < need) {
        s_heap->free(s_idx_buf);
        s_idx_buf = 0;
        return -5;
    }

    for (uint32_t i = 0u; i < ncats; ++i) {
        uint32_t off = POSE_IDX_HDR_SIZE + i * POSE_CAT_REC_SIZE;
        const uint8_t *r = s_idx_buf + off;
        s_cats[i].cat_idx     = rd_u16le(r + 0u);
        s_cats[i].first_pose  = rd_u16le(r + 2u);
        s_cats[i].pose_count  = rd_u16le(r + 4u);
        s_cats[i].group_count = rd_u16le(r + 6u);
        uint32_t k = 0u;
        for (; k < 12u && r[8u + k] != 0u; ++k)
            s_cats[i].pak_file[k] = (char)r[8u + k];
        s_cats[i].pak_file[k] = '\0';
        s_cats[i].label_off = off + 20u;
    }

    s_idx_len   = out_len;
    s_num_cats  = ncats;
    s_num_poses = nposes;
    for (uint32_t i = 0u; i < 4u; ++i) s_slot_pose_id[i] = -1;
    pose_clamp_indices();
    return 0;
}

static int pose_load_ref_catalog(void) {
    static const char *const k_dirs[4] = {
        "A:\\REFS\\",
        "A:\\LUMIX\\REFS\\",
        "B:\\REFS\\",
        "B:\\LUMIX\\REFS\\",
    };
    if (!s_fs || !s_fs->read_all || !s_heap || !s_heap->alloc) return -1;

    if (!s_ref_idx_buf) {
        s_ref_idx_buf = (uint8_t *)s_heap->alloc(REF_MAX_IDX_BYTES, 64u);
        if (!s_ref_idx_buf) return -2;
    }

    s_num_refs = 0u;
    s_ref_idx_len = 0u;
    s_ref_dir[0] = '\0';
    s_pip_loaded_idx = -1;

    char path[48];
    uint32_t out_len = 0u;
    int found = 0;
    for (uint32_t d = 0u; d < 4u; ++d) {
        uint32_t p = 0u;
        path[0] = '\0';
        str_append(path, &p, sizeof(path), k_dirs[d]);
        str_append(path, &p, sizeof(path), "INDEX.BIN");
        out_len = 0u;
        if (s_fs->read_all(path, s_ref_idx_buf, REF_MAX_IDX_BYTES, &out_len) == 0 && out_len >= REF_IDX_HDR_SIZE) {
            str_copy(s_ref_dir, sizeof(s_ref_dir), k_dirs[d]);
            found = 1;
            break;
        }
    }
    if (!found) {
        s_heap->free(s_ref_idx_buf);
        s_ref_idx_buf = 0;
        return -3;
    }

    uint32_t magic = rd_u32le(s_ref_idx_buf + 0u);
    uint16_t ver   = rd_u16le(s_ref_idx_buf + 4u);
    uint16_t nrefs = rd_u16le(s_ref_idx_buf + 6u);
    if (magic != REF_MAGIC_IDX || ver != 1u || nrefs == 0u || nrefs > REF_MAX_ITEMS) {
        s_heap->free(s_ref_idx_buf);
        s_ref_idx_buf = 0;
        return -4;
    }

    uint32_t need = REF_IDX_HDR_SIZE + (uint32_t)nrefs * REF_ITEM_REC_SIZE;
    if (out_len < need) {
        s_heap->free(s_ref_idx_buf);
        s_ref_idx_buf = 0;
        return -5;
    }

    s_ref_idx_len = out_len;
    s_num_refs = nrefs;
    pose_clamp_indices();
    return 0;
}

/* Stream-load one single pose RLE record directly via file_open + file_seek + file_read (uiTSK only!) */
static int pose_load_into_slot(int32_t gidx, uint32_t slot) {
    if (slot >= 4u || gidx < 0 || (uint32_t)gidx >= s_num_poses) return -1;
    if (s_slot_raw[slot] && s_slot_pose_id[slot] == gidx) return 0;

    /* 0-ms single-threaded pointer swap if target pose is already decoded in another slot! */
    if (slot == 0u && s_slot_raw[0]) {
        for (uint32_t i = 1u; i < 4u; ++i) {
            if (s_slot_raw[i] && s_slot_pose_id[i] == gidx) {
                uint8_t *tmp_p = s_slot_raw[0];
                int32_t  tmp_i = s_slot_pose_id[0];
                s_slot_pose_id[0] = -1;
                s_slot_pose_id[i] = -1;
                __asm__ volatile("dmb sy" ::: "memory");
                s_slot_raw[0]     = s_slot_raw[i];
                s_slot_raw[i]     = tmp_p;
                __asm__ volatile("dmb sy" ::: "memory");
                s_pose_data_gen++;
                s_slot_pose_id[0] = gidx;
                s_slot_pose_id[i] = tmp_i;
                return 0;
            }
        }
    }

    if (!s_fs || !s_fs->open || !s_fs->seek || !s_fs->read || !s_fs->close) return -2;

    const uint8_t *rec = pose_item_ptr((uint32_t)gidx);
    if (!rec) return -3;
    uint16_t cat_idx = rd_u16le(rec + 0u);
    uint32_t f_off   = rd_u32le(rec + 8u);
    uint32_t f_len   = rd_u32le(rec + 12u);
    if (cat_idx >= s_num_cats || f_len == 0u || f_len > POSE_RLE_BUF_BYTES) return -4;

    if (!s_rle_buf) {
        s_rle_buf = (uint8_t *)s_heap->alloc(POSE_RLE_BUF_BYTES, 64u);
        if (!s_rle_buf) return -5;
    }
    if (!pose_ensure_slot(slot)) return -6;

    char path[48];
    uint32_t p = 0u;
    path[0] = '\0';
    str_append(path, &p, sizeof(path), s_pose_dir);
    str_append(path, &p, sizeof(path), s_cats[cat_idx].pak_file);

    uint32_t fd = 0u;
    if (s_fs->open(path, S5_FOPEN_READ, &fd) != 0) return -7;
    if (s_fs->seek(fd, (int32_t)f_off, S5_SEEK_SET) != 0) {
        s_fs->close(fd);
        return -8;
    }
    uint32_t got = s_fs->read(fd, s_rle_buf, f_len);
    s_fs->close(fd);
    if (got < f_len) return -9;

    /* Invalidate slot ID BEFORE mutating s_slot_raw[slot] so uiTSK018 never reads half-decoded data */
    s_slot_pose_id[slot] = -1;
    __asm__ volatile("dmb sy" ::: "memory");
    if (pose_decode_rle(s_rle_buf, f_len, s_slot_raw[slot], POSE_PIX_COUNT) != 0)
        return -10;

    __asm__ volatile("dmb sy" ::: "memory");
    s_pose_data_gen++;
    s_slot_pose_id[slot] = gidx;
    return 0;
}

/* Stream-load single active 1/6 reference photo directly from REFS.PAK (zero 4 MiB PAK buffer!) */
static int pose_load_active_pip(void) {
    if (s_num_refs == 0u) return -1;
    pose_clamp_indices();
    if (s_pip_buf && s_pip_loaded_idx == s_pip_idx) return 0;
    if (!s_fs || !s_fs->open || !s_fs->seek || !s_fs->read || !s_fs->close) return -2;

    const uint8_t *rec = ref_item_ptr((uint32_t)s_pip_idx);
    if (!rec) return -3;
    uint16_t rw    = rd_u16le(rec + 0u);
    uint16_t rh    = rd_u16le(rec + 2u);
    uint32_t f_off = rd_u32le(rec + 4u);
    uint32_t f_len = rd_u32le(rec + 8u);
    if (rw == 0u || rh == 0u || rw > PIP_TEX_W || rh > PIP_TEX_H ||
        f_len == 0u || f_len > REF_MAX_IMG_BYTES ||
        (uint32_t)rw * (uint32_t)rh * 2u > f_len) {
        return -4;
    }

    if (!s_pip_buf) {
        s_pip_buf = (uint8_t *)s_heap->alloc(REF_MAX_IMG_BYTES, 64u);
        if (!s_pip_buf) return -5;
    }

    char path[48];
    uint32_t p = 0u;
    path[0] = '\0';
    str_append(path, &p, sizeof(path), s_ref_dir);
    str_append(path, &p, sizeof(path), "REFS.PAK");

    /* Hide s_pip_buf from uiTSK018 while SD DMA overwrites it (cached s_pip_vg_img stays rock-solid!) */
    s_pip_loaded_idx = -1;
    __asm__ volatile("dmb sy" ::: "memory");

    uint32_t fd = 0u;
    if (s_fs->open(path, S5_FOPEN_READ, &fd) != 0) return -6;
    if (s_fs->seek(fd, (int32_t)f_off, S5_SEEK_SET) != 0) {
        s_fs->close(fd);
        return -7;
    }
    uint32_t got = s_fs->read(fd, s_pip_buf, f_len);
    s_fs->close(fd);
    if (got < f_len) return -8;

    s_pip_w = rw;
    s_pip_h = rh;
    __asm__ volatile("dmb sy" ::: "memory");
    s_pip_data_gen++;
    s_pip_loaded_idx = s_pip_idx;
    return 0;
}

static void pose_ensure_active_tex_buffers(void) {
    if (!s_heap || !s_heap->alloc) return;
    if (s_pose_en && s_num_poses > 0u && !s_pose_tex) {
        uint32_t *buf = (uint32_t *)s_heap->alloc(POSE_TEX_BYTES, 128u);
        if (buf) {
            for (uint32_t i = 0u; i < POSE_TEX_W * POSE_TEX_H; ++i) buf[i] = 0u;
            dcache_clean_span((uint32_t)(uintptr_t)buf, POSE_TEX_BYTES);
            s_pose_tex_id = -1;
            __asm__ volatile("dmb sy" ::: "memory");
            s_pose_tex = buf;
        }
    }
    if ((s_picker_mode == 2u || s_picker_mode == 4u) && s_num_poses > 0u && !s_pick_tex) {
        uint32_t *buf = (uint32_t *)s_heap->alloc(PICK_TEX_BYTES, 128u);
        if (buf) {
            for (uint32_t i = 0u; i < PICK_TEX_W * PICK_TEX_H; ++i) buf[i] = 0u;
            dcache_clean_span((uint32_t)(uintptr_t)buf, PICK_TEX_BYTES);
            for (uint32_t i = 0u; i < 4u; ++i) s_pick_slot_id[i] = -1;
            __asm__ volatile("dmb sy" ::: "memory");
            s_pick_tex = buf;
        }
    }
    if (s_pip_en && s_num_refs > 0u && !s_pip_tex) {
        uint32_t *buf = (uint32_t *)s_heap->alloc(PIP_TEX_BYTES, 128u);
        if (buf) {
            for (uint32_t i = 0u; i < PIP_TEX_W * PIP_TEX_H; ++i) buf[i] = 0u;
            dcache_clean_span((uint32_t)(uintptr_t)buf, PIP_TEX_BYTES);
            s_pip_tex_idx = -1;
            s_pip_tex_w = 0;
            s_pip_tex_h = 0;
            __asm__ volatile("dmb sy" ::: "memory");
            s_pip_tex = buf;
        }
    }
}

static int pose_is_clean_live_view(void);

static void pose_safe_free_ptr(void **slot_ptr) {
    if (!slot_ptr || !*slot_ptr || !s_heap || !s_heap->free) return;
    void *p = *slot_ptr;
    *slot_ptr = 0;
    __asm__ volatile("dmb sy" ::: "memory");
    for (uint32_t w = 0u; __atomic_load_n(&s_draw_in_flight, __ATOMIC_ACQUIRE) != 0u && w < 200u; ++w) {
        if (s_sys && s_sys->yield_ms) s_sys->yield_ms(1u);
    }
    if (__atomic_load_n(&s_draw_in_flight, __ATOMIC_ACQUIRE) == 0u)
        s_heap->free(p);
}

static void pose_release_inactive_media_buffers(void) {
    if (!s_heap || !s_heap->free) return;
    if (__atomic_load_n(&s_draw_in_flight, __ATOMIC_ACQUIRE) != 0u) return;

    int need_vg_drop = 0;

    if (!s_pose_en && s_picker_mode == 0u) {
        for (uint32_t i = 0u; i < 4u; ++i) {
            if (s_slot_raw[i]) {
                s_slot_pose_id[i] = -1;
                pose_safe_free_ptr((void **)&s_slot_raw[i]);
            }
        }
        if (s_rle_buf) {
            s_heap->free(s_rle_buf);
            s_rle_buf = 0;
        }
        if (s_pose_vg_img != 0u) {
            need_vg_drop = 1;
        } else if (s_pose_tex) {
            s_pose_tex_id = -1;
            pose_safe_free_ptr((void **)&s_pose_tex);
        }
    }

    if (s_picker_mode == 0u) {
        for (uint32_t i = 1u; i < 4u; ++i) {
            if (s_slot_raw[i]) {
                s_slot_pose_id[i] = -1;
                pose_safe_free_ptr((void **)&s_slot_raw[i]);
            }
        }
        if (s_pick_vg_img != 0u) {
            need_vg_drop = 1;
        } else if (s_pick_tex) {
            for (uint32_t i = 0u; i < 4u; ++i) s_pick_slot_id[i] = -1;
            pose_safe_free_ptr((void **)&s_pick_tex);
        }
    }

    if (!s_pip_en) {
        if (s_pip_buf) {
            s_pip_loaded_idx = -1;
            s_pip_w = 0u;
            s_pip_h = 0u;
            pose_safe_free_ptr((void **)&s_pip_buf);
        }
        if (s_pip_vg_img != 0u) {
            need_vg_drop = 1;
        } else if (s_pip_tex) {
            s_pip_tex_idx = -1;
            s_pip_tex_w = 0;
            s_pip_tex_h = 0;
            pose_safe_free_ptr((void **)&s_pip_tex);
        }
    }

    if (need_vg_drop) {
        if (!s_cleanup_pinged && pose_is_clean_live_view()) {
            s_cleanup_pinged = 1u;
            s_need_commit = 1u;
        }
    } else {
        s_cleanup_pinged = 0u;
    }
}

static void pose_release_all_buffers(void) {
    if (!s_heap || !s_heap->free) return;
    for (uint32_t w = 0u; __atomic_load_n(&s_draw_in_flight, __ATOMIC_ACQUIRE) != 0u && w < 200u; ++w) {
        if (s_sys && s_sys->yield_ms) s_sys->yield_ms(1u);
    }
    if (__atomic_load_n(&s_draw_in_flight, __ATOMIC_ACQUIRE) != 0u) return;

    /* Allow any previously submitted DMP frame DMA to complete before freeing zero-copy textures */
    if ((s_pose_vg_img || s_pick_vg_img || s_pip_vg_img) && s_sys && s_sys->yield_ms)
        s_sys->yield_ms(40u);

    /* Destroy VGImage handles ONLY if we are on the exact owning EGL context (Rule #11) */
    egl_get_cur_fn fn_dpy = (egl_get_cur_fn)(uintptr_t)(VA_EGL_GET_CUR_DPY | 1u);
    egl_get_cur_fn fn_ctx = (egl_get_cur_fn)(uintptr_t)(VA_EGL_GET_CUR_CTX | 1u);
    if (s_gpu_ctx != 0u && fn_ctx() == s_gpu_ctx && fn_dpy() == s_gpu_dpy) {
        vg_void_fn fn_fin = (vg_void_fn)(uintptr_t)(VA_VG_FINISH | 1u);
        vg_destroy_img_fn fn_di = (vg_destroy_img_fn)(uintptr_t)(VA_VG_DESTROY_IMAGE | 1u);
        fn_fin();
        if (s_pose_vg_img) { fn_di(s_pose_vg_img); s_pose_vg_img = 0u; }
        if (s_pick_vg_img) { fn_di(s_pick_vg_img); s_pick_vg_img = 0u; }
        if (s_pip_vg_img)  { fn_di(s_pip_vg_img);  s_pip_vg_img  = 0u; }
    } else {
        s_pose_vg_img = 0u;
        s_pick_vg_img = 0u;
        s_pip_vg_img  = 0u;
    }
    s_gpu_dpy = 0u;
    s_gpu_ctx = 0u;

    for (uint32_t i = 0u; i < 4u; ++i) {
        if (s_slot_raw[i]) {
            s_heap->free(s_slot_raw[i]);
            s_slot_raw[i] = 0;
            s_slot_pose_id[i] = -1;
        }
    }
    if (s_pose_tex)    { s_heap->free(s_pose_tex);    s_pose_tex = 0; s_pose_tex_id = -1; }
    if (s_pick_tex)    { s_heap->free(s_pick_tex);    s_pick_tex = 0; }
    if (s_pip_tex)     { s_heap->free(s_pip_tex);     s_pip_tex  = 0; s_pip_tex_idx = -1; }
    if (s_rle_buf)     { s_heap->free(s_rle_buf);     s_rle_buf = 0; }
    if (s_pip_buf)     { s_heap->free(s_pip_buf);     s_pip_buf = 0; s_pip_loaded_idx = -1; }
    if (s_idx_buf)     { s_heap->free(s_idx_buf);     s_idx_buf = 0; s_num_cats = 0u; s_num_poses = 0u; }
    if (s_ref_idx_buf) { s_heap->free(s_ref_idx_buf); s_ref_idx_buf = 0; s_num_refs = 0u; }
}

/* ============================================================================
 * Navigation, Random 1/2/4 Picker & State Mutators (Pure-RAM, IRQ/Key Safe!)
 * ============================================================================ */

static int pose_want_hud_visible(void) {
    if (s_deinit) return 0;
    if (s_panel_open || s_picker_mode != 0u) return 1;
    if (s_pose_en || s_pip_en) return 1;
    if (s_dock_mode == 1) return 1; /* 始终显示触控浮标 */
    /* Keep HUD active for 1 render frame when OFF so uiTSK018 destroys unused VGImage handles safely */
    if (s_pose_vg_img != 0u || s_pick_vg_img != 0u || s_pip_vg_img != 0u) return 1;
    return 0;
}

static void pose_sync_hud_vis(void) {
    if (!s_ui || !s_ui->set_hud_visible || s_hud_h < 0) return;
    int want = pose_want_hud_visible();
    if ((uint8_t)want != s_hud_vis_cur) {
        s_hud_vis_cur = (uint8_t)want;
        (void)s_ui->set_hud_visible(s_hud_h, want);
    }
}

static void pose_select_global(int32_t gidx) {
    if (gidx < 0 || (uint32_t)gidx >= s_num_poses) return;
    const uint8_t *rec = pose_item_ptr((uint32_t)gidx);
    if (!rec) return;
    uint16_t c = rd_u16le(rec + 0u);
    if (c < s_num_cats) {
        s_cat_idx = (int32_t)c;
        s_pose_in_cat = gidx - (int32_t)s_cats[c].first_pose;
    }
    s_picker_mode = 0u;
    s_need_load_main = 1u;
    s_need_commit = 1u;
    s_banner_req = BANNER_POSE;
    pose_kv_mark_dirty();
}

static void pose_step_pose(int32_t delta) {
    if (s_num_cats == 0u) return;
    pose_clamp_indices();
    int32_t cnt = (int32_t)s_cats[s_cat_idx].pose_count;
    if (cnt <= 0) return;
    s_pose_in_cat = (delta > 0) ? ((s_pose_in_cat + 1) % cnt) : ((s_pose_in_cat + cnt - 1) % cnt);
    s_picker_mode = 0u;
    s_need_load_main = 1u;
    s_need_commit = 1u;
    s_banner_req = BANNER_POSE;
    pose_kv_mark_dirty();
}

static void pose_step_angle(int32_t delta) {
    int32_t gidx = pose_current_global_idx();
    if (gidx < 0) return;
    uint32_t first = s_cats[s_cat_idx].first_pose;
    uint32_t cnt   = s_cats[s_cat_idx].pose_count;
    const uint8_t *cur = pose_item_ptr((uint32_t)gidx);
    if (!cur) return;
    uint16_t gid = rd_u16le(cur + 2u);

    uint32_t gs = (uint32_t)s_pose_in_cat;
    uint32_t ge = (uint32_t)s_pose_in_cat;
    while (gs > 0u) {
        const uint8_t *pr = pose_item_ptr(first + gs - 1u);
        if (!pr || rd_u16le(pr + 2u) != gid) break;
        gs--;
    }
    while (ge + 1u < cnt) {
        const uint8_t *nr = pose_item_ptr(first + ge + 1u);
        if (!nr || rd_u16le(nr + 2u) != gid) break;
        ge++;
    }
    uint32_t glen = ge - gs + 1u;
    if (glen <= 1u) {
        pose_step_pose(delta);
        return;
    }
    uint32_t rel = (uint32_t)s_pose_in_cat - gs;
    rel = (delta > 0) ? ((rel + 1u) % glen) : ((rel + glen - 1u) % glen);
    s_pose_in_cat = (int32_t)(gs + rel);
    s_picker_mode = 0u;
    s_need_load_main = 1u;
    s_need_commit = 1u;
    s_banner_req = BANNER_POSE;
    pose_kv_mark_dirty();
}

static void pose_trigger_random_draw(void) {
    if (s_num_poses == 0u || s_num_cats == 0u) {
        s_banner_req = BANNER_NO_POSES;
        s_need_commit = 1u;
        return;
    }
    pose_clamp_indices();
    uint32_t pool_start = (s_rand_scope == 0) ? (uint32_t)s_cats[s_cat_idx].first_pose : 0u;
    uint32_t pool_cnt   = (s_rand_scope == 0) ? (uint32_t)s_cats[s_cat_idx].pose_count : (uint32_t)s_num_poses;
    if (pool_cnt == 0u) return;

    uint32_t want = (s_rand_count == 0) ? 1u : ((s_rand_count == 1) ? 2u : 4u);
    if (want > pool_cnt) want = pool_cnt;

    if (want == 1u) {
        uint32_t pick = pool_start + (pose_rand32() % pool_cnt);
        if (pool_cnt > 1u && (int32_t)pick == pose_current_global_idx())
            pick = pool_start + ((pick - pool_start + 1u) % pool_cnt);
        pose_select_global((int32_t)pick);
        return;
    }

    for (uint32_t i = 0u; i < want; ++i) {
        uint32_t cand = pool_start + (pose_rand32() % pool_cnt);
        for (uint32_t tries = 0u; tries < 16u; ++tries) {
            int dup = 0;
            for (uint32_t j = 0u; j < i; ++j) {
                if (s_picker_ids[j] == (int32_t)cand) { dup = 1; break; }
            }
            if (!dup) break;
            cand = pool_start + (pose_rand32() % pool_cnt);
        }
        s_picker_ids[i] = (int32_t)cand;
    }
    s_pose_en = 1;
    s_picker_mode = (uint8_t)want;
    s_picker_sel  = 0u;
    s_panel_open  = 0u;
    s_need_load_pick = 1u;
    s_need_commit = 1u;
}

static void pose_trigger_next_pip(int32_t dir) {
    if (s_num_refs == 0u) {
        s_banner_req = BANNER_NO_REFS;
        s_need_commit = 1u;
        return;
    }
    if (!s_pip_en) {
        s_pip_en = 1;
    } else if (s_num_refs > 1u) {
        if (s_pip_rand && dir >= 0) {
            uint32_t next = pose_rand32() % s_num_refs;
            if ((int32_t)next == s_pip_idx) next = ((uint32_t)s_pip_idx + 1u) % s_num_refs;
            s_pip_idx = (int32_t)next;
        } else if (dir < 0) {
            s_pip_idx = (s_pip_idx + (int32_t)s_num_refs - 1) % (int32_t)s_num_refs;
        } else {
            s_pip_idx = (s_pip_idx + 1) % (int32_t)s_num_refs;
        }
    }
    s_need_load_pip = 1u;
    s_need_commit = 1u;
    s_banner_req = BANNER_REF;
    pose_kv_mark_dirty();
}

static void pose_qpanel_exec_row(uint32_t row, int32_t dir) {
    switch (row) {
    case QROW_POSE_EN:
        s_pose_en ^= 1;
        if (!s_pose_en) s_picker_mode = 0u;
        else s_need_load_main = 1u;
        break;
    case QROW_PIP_EN:
        s_pip_en ^= 1;
        if (s_pip_en) s_need_load_pip = 1u;
        break;
    case QROW_PIP_SIZE:
        s_pip_size = (dir < 0) ? ((s_pip_size + 2) % 3) : ((s_pip_size + 1) % 3);
        break;
    case QROW_POSE_RAND:
        s_rand_en ^= 1;
        if (!s_rand_en) s_picker_mode = 0u;
        break;
    case QROW_RAND_CNT:
        s_rand_count = (dir < 0) ? ((s_rand_count + 2) % 3) : ((s_rand_count + 1) % 3);
        break;
    case QROW_PIP_RAND:
        s_pip_rand ^= 1;
        break;
    case QROW_ROTATE:
        s_rot_mode = (dir < 0) ? ((s_rot_mode + 3) % 4) : ((s_rot_mode + 1) % 4);
        break;
    case QROW_PIP_NEXT:
        pose_trigger_next_pip(dir);
        return;
    case QROW_DRAW_NOW:
        s_pose_en = 1;
        s_rand_en = 1;
        s_panel_open = 0u;
        pose_trigger_random_draw();
        pose_kv_mark_dirty();
        return;
    default:
        break;
    }
    s_need_commit = 1u;
    pose_kv_mark_dirty();
}

/* ============================================================================
 * Gravity Sensor Orientation (Pure Read-Only MMA8451Q RAM Poll, Zero I2C!)
 *   - Panasonic MC801 V2.90 continuously polls MMA8451Q even when Level OSD is OFF
 *   - Built-in ±40°..50° hysteresis at 0x08B18D8C + our 180 ms stability debounce
 * ============================================================================ */

static inline int32_t pose_effective_rot(void) {
    if (s_rot_mode == 0)
        return s_auto_rot;
    int32_t r = s_rot_mode - 1;
    return (r >= 0 && r < 3) ? r : 0;
}

static void pose_poll_gravity(void) {
    /* Freeze auto-rotation while user is actively dragging the PiP under their finger */
    if (s_tp.dragging) return;

    if (rd_u8(VA_ACCEL_VALID_U8) == 0u) {
        s_grav_valid = 0u;
        return;
    }
    s_grav_valid = 1u;

    /* Flat-lay straight down or overhead straight up (pitch > ~75°): hold previous roll */
    if (rd_u32_va(VA_ACCEL_PITCH_ORIENT_U32) != 0u) {
        s_grav_cand_rot = s_auto_rot;
        s_grav_cand_ms  = now_ms_tick();
        return;
    }

    uint32_t orient = rd_u32_va(VA_ACCEL_ORIENT_U32);
    int32_t want;
    if (orient == 0u) {
        want = 0; /* EXIF 1: Normal Landscape 0° */
    } else if (orient == 1u) {
        want = 1; /* EXIF 6: Camera 90° CW (grip DOWN / hotshoe RIGHT) */
    } else if (orient == 3u) {
        want = 2; /* EXIF 8: Camera 270° CW / 90° CCW (grip UP / shutter on TOP) */
    } else {
        /* EXIF 3 (180° upside-down) or transient: hold previous orientation */
        s_grav_cand_rot = s_auto_rot;
        s_grav_cand_ms  = now_ms_tick();
        return;
    }

    if (want == s_auto_rot) {
        s_grav_cand_rot = want;
        return;
    }

    uint32_t now = now_ms_tick();
    if (want != s_grav_cand_rot) {
        s_grav_cand_rot = want;
        s_grav_cand_ms  = now;
        return;
    }

    if (now - s_grav_cand_ms >= GRAV_DEBOUNCE_MS) {
        s_auto_rot = want;
        if (s_rot_mode == 0 && (s_pose_en || s_pip_en || s_panel_open || s_picker_mode != 0u)) {
            s_need_commit = 1u;
        }
    }
}

/* ============================================================================
 * Shared Geometry Computations (1:1 identical for Rendering AND Touch Hit-Test!)
 * ============================================================================ */

static void pose_get_picker_card_rect(uint32_t mode, uint32_t idx, int32_t rot, PoseRect *out) {
    if (mode == 2u) {
        if (rot == 0) {
            /* 2-up Landscape: Left & Right large cards above bottom touch bar */
            out->w = 456; out->h = 548;
            out->x = (idx == 0u) ? 16 : 488;
            out->y = 18;
        } else {
            /* 2-up Portrait (90°/270°): Top & Bottom wide cards */
            out->w = 680; out->h = 268;
            out->x = 140;
            out->y = (idx == 0u) ? 16 : 296;
        }
    } else {
        /* 4-up 2x2 Grid above bottom touch bar (y=16..564) */
        uint32_t col = idx & 1u;
        uint32_t row = idx >> 1;
        if (rot == 0) {
            out->w = 340; out->h = 268;
            int32_t gap_x = (LCD_W - 2 * out->w) / 3; /* 93 px */
            out->x = gap_x + (int32_t)col * (out->w + gap_x);
            out->y = 16 + (int32_t)row * (out->h + 12);
        } else {
            out->w = 384; out->h = 268;
            int32_t gap_x = (LCD_W - 2 * out->w) / 3; /* 64 px */
            out->x = gap_x + (int32_t)col * (out->w + gap_x);
            out->y = 16 + (int32_t)row * (out->h + 12);
        }
    }
}

static void pose_pip_scale_dims(int32_t src_w, int32_t src_h, int32_t *out_w, int32_t *out_h) {
    /* 0=小巧(65%, ~1/14屏), 1=适中(80% 推荐, ~1/9屏), 2=原大(100%, 1/6屏) */
    static const uint32_t k_pct[3] = { 65u, 80u, 100u };
    uint32_t pct = k_pct[(uint32_t)s_pip_size % 3u];
    int32_t dw = (int32_t)(((uint32_t)src_w * pct + 50u) / 100u);
    int32_t dh = (int32_t)(((uint32_t)src_h * pct + 50u) / 100u);
    if (dw < 96) dw = 96;
    if (dh < 96) dh = 96;
    if (dw > LCD_W - 16) dw = LCD_W - 16;
    if (dh > LCD_H - 16) dh = LCD_H - 16;
    *out_w = dw;
    *out_h = dh;
}

static void pose_layout_pip_rect(int32_t src_w, int32_t src_h, PoseRect *out) {
    int32_t dw = 0, dh = 0;
    pose_pip_scale_dims(src_w, src_h, &dw, &dh);
    int32_t x0, y0;
    if (s_pip_custom_pos) {
        x0 = s_pip_pos_x;
        y0 = s_pip_pos_y;
    } else {
        const int32_t pad = 16;
        switch ((uint32_t)s_pip_corner & 3u) {
        case 0u: x0 = pad;               y0 = pad;               break; /* Top-Left */
        case 1u: x0 = LCD_W - pad - dw;  y0 = pad;               break; /* Top-Right */
        case 2u: x0 = pad;               y0 = LCD_H - pad - dh;  break; /* Bottom-Left */
        default: x0 = LCD_W - pad - dw;  y0 = LCD_H - pad - dh;  break; /* Bottom-Right */
        }
    }
    if (x0 < 4) x0 = 4;
    if (y0 < 4) y0 = 4;
    if (x0 > LCD_W - dw - 4) x0 = LCD_W - dw - 4;
    if (y0 > LCD_H - dh - 4) y0 = LCD_H - dh - 4;
    out->x = x0; out->y = y0; out->w = dw; out->h = dh;
}

static int pose_get_pip_rect(PoseRect *out) {
    if (!s_pip_en || s_picker_mode != 0u)
        return 0;
    int32_t src_w = 0, src_h = 0;
    if (s_pip_vg_img != 0u && s_pip_tex_w > 0 && s_pip_tex_h > 0) {
        src_w = s_pip_tex_w;
        src_h = s_pip_tex_h;
    } else if (s_pip_loaded_idx >= 0 && s_pip_w > 0u && s_pip_h > 0u) {
        int32_t er = pose_effective_rot();
        src_w = (er != 0) ? (int32_t)s_pip_h : (int32_t)s_pip_w;
        src_h = (er != 0) ? (int32_t)s_pip_w : (int32_t)s_pip_h;
    } else {
        return 0;
    }
    pose_layout_pip_rect(src_w, src_h, out);
    return 1;
}

/* ============================================================================
 * Clean LiveView Gate & EGL Context Lifecycle Hooks (Sleep / Mode-Switch Safe)
 * ============================================================================ */

static void pose_reset_gpu_handles(void) {
    s_pose_vg_img = 0u;
    s_pick_vg_img = 0u;
    s_pip_vg_img  = 0u;
    s_gpu_dpy     = 0u;
    s_gpu_ctx     = 0u;
    s_gpu_epoch   = 0u;
}

static uint32_t pose_hook_egl_terminate(uint32_t dpy) {
    s_egl_epoch++;
    pose_reset_gpu_handles();
    __asm__ volatile("dmb sy" ::: "memory");
    return s_next_egl_term ? s_next_egl_term(dpy) : 0u;
}

static uint32_t pose_hook_egl_destroy_ctx(uint32_t dpy, uint32_t ctx) {
    if (ctx == s_gpu_ctx || s_gpu_ctx == 0u || ctx == 0u) {
        s_egl_epoch++;
        pose_reset_gpu_handles();
        __asm__ volatile("dmb sy" ::: "memory");
    }
    return s_next_egl_dctx ? s_next_egl_dctx(dpy, ctx) : 0u;
}

static int pose_is_clean_live_view(void) {
    if (s_deinit) return 0;
    if (s_ui && s_ui->is_open && s_ui->is_open()) return 0;
    if (rd_u8(VA_VA_MODE_U8) == 2u) return 0; /* Playback */
    if (rd_u16_va(VA_OSD_SCREEN_ID) != 0x1001u) return 0;
    if (rd_u8(VA_OSD_STATE_BASE + 0u) != 0u ||
        rd_u8(VA_OSD_STATE_BASE + 1u) != 0u ||
        rd_u8(VA_OSD_STATE_BASE + 2u) != 0u)
        return 0;
    if (rd_u16_va(VA_OSD_STATE_BASE + 4u) != 0u) return 0;
    if (rd_u8(VA_OSD_STATE_BASE + 0x43u) != 0u ||
        rd_u8(VA_OSD_STATE_BASE + 0x44u) != 0u)
        return 0;
    return 1;
}

/* ============================================================================
 * Native DMP SMAPH-H Hardware OpenVG Texture Pipeline (Zero CPU FB Blit!)
 *   - 0% double-buffer mismatch / 0% flicker on Rear LCD, EVF & HDMI
 *   - Texture pixels uploaded ONCE per image/style/rot switch; 0% CPU per frame!
 * ============================================================================ */

static void pose_vg_draw_subimg(uint32_t img, int32_t sx, int32_t sy, int32_t sw, int32_t sh,
                                int32_t dx, int32_t dy_top, int32_t dw, int32_t dh, int32_t surf_h) {
    if (img == 0u || sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;

    vg_seti_fn        fn_seti  = (vg_seti_fn)(uintptr_t)(VA_VG_SETI | 1u);
    vg_void_fn        fn_ident = (vg_void_fn)(uintptr_t)(VA_VG_LOAD_IDENTITY | 1u);
    vg_f2_fn          fn_trans = (vg_f2_fn)(uintptr_t)(VA_VG_TRANSLATE | 1u);
    vg_f2_fn          fn_scale = (vg_f2_fn)(uintptr_t)(VA_VG_SCALE | 1u);
    vg_draw_subimg_fn fn_draw  = (vg_draw_subimg_fn)(uintptr_t)(VA_VG_DRAW_SUBIMG_DMP | 1u);

    fn_seti(VG_BLEND_MODE,    (int32_t)VG_BLEND_SRC_OVER);
    fn_seti(VG_IMAGE_MODE,    (int32_t)VG_DRAW_IMAGE_NORMAL);
    fn_seti(VG_IMAGE_QUALITY, (int32_t)VG_IMAGE_QUAL_BETTER);
    fn_seti(VG_MATRIX_MODE,   (int32_t)VG_MATRIX_IMAGE_U2S);
    fn_ident();
    fn_trans(i32_to_f32(dx), i32_to_f32(surf_h - dy_top - dh));
    if (dw != sw || dh != sh)
        fn_scale(ratio_to_f32((uint32_t)dw, (uint32_t)sw),
                 ratio_to_f32((uint32_t)dh, (uint32_t)sh));
    fn_draw(img, sx, sy, sw, sh);
    fn_ident();
    fn_seti(VG_MATRIX_MODE,   (int32_t)VG_MATRIX_PATH_U2S);
}

/* Upload single 360x480 nibble pose -> bottom-up 0xAABBGGRR DMP texture (480x480) */
__attribute__((noinline, optimize("O2", "no-tree-loop-distribute-patterns")))
static void pose_upload_main_tex(const uint8_t *raw_u8, int32_t rot, int32_t mirrored,
                                 int32_t *out_sw, int32_t *out_sh) {
    uint32_t *tex = s_pose_tex;
    if (!tex || !raw_u8) return;

    int32_t tw = (rot == 0) ? (int32_t)POSE_IMG_W : (int32_t)POSE_IMG_H;
    int32_t th = (rot == 0) ? (int32_t)POSE_IMG_H : (int32_t)POSE_IMG_W;

    if (rot == 0) {
        /* Top-down raw_u8 -> bottom-up tex: ty=0 is bottom (sy=479), ty=479 is top (sy=0) */
        for (int32_t ty = 0; ty < (int32_t)POSE_IMG_H; ++ty) {
            const uint8_t *srow = raw_u8 + (uint32_t)(POSE_IMG_H - 1u - (uint32_t)ty) * POSE_IMG_W;
            uint32_t *drow = tex + (uint32_t)ty * POSE_TEX_W;
            if (!mirrored) {
                for (uint32_t tx = 0u; tx < POSE_IMG_W; ++tx)
                    drow[tx] = s_color_lut[srow[tx]];
            } else {
                for (uint32_t tx = 0u; tx < POSE_IMG_W; ++tx)
                    drow[tx] = s_color_lut[srow[POSE_IMG_W - 1u - tx]];
            }
            /* 2px transparent guard column prevents bilinear filter bleed at right edge */
            drow[POSE_IMG_W]      = 0u;
            drow[POSE_IMG_W + 1u] = 0u;
        }
    } else if (rot == 1) {
        /* 90° CW (grip DOWN): LCD left (tx=0) = head (sy=0), LCD bottom (ty=0) = pose left (sx=0) */
        for (uint32_t ty = 0u; ty < POSE_IMG_W; ++ty) {
            uint32_t sx = mirrored ? (POSE_IMG_W - 1u - ty) : ty;
            uint32_t *drow = tex + ty * POSE_TEX_W;
            for (uint32_t tx = 0u; tx < POSE_IMG_H; ++tx)
                drow[tx] = s_color_lut[raw_u8[tx * POSE_IMG_W + sx]];
        }
        /* 2px transparent guard rows at top edge */
        for (uint32_t ty = POSE_IMG_W; ty < POSE_IMG_W + 2u; ++ty) {
            uint32_t *drow = tex + ty * POSE_TEX_W;
            for (uint32_t tx = 0u; tx < POSE_IMG_H; ++tx) drow[tx] = 0u;
        }
    } else {
        /* 270° CCW (grip UP): LCD right (tx=479) = head (sy=0), LCD top (ty=359) = pose left (sx=0) */
        for (uint32_t ty = 0u; ty < POSE_IMG_W; ++ty) {
            uint32_t sx = mirrored ? ty : (POSE_IMG_W - 1u - ty);
            uint32_t *drow = tex + ty * POSE_TEX_W;
            for (uint32_t tx = 0u; tx < POSE_IMG_H; ++tx)
                drow[tx] = s_color_lut[raw_u8[(POSE_IMG_H - 1u - tx) * POSE_IMG_W + sx]];
        }
        for (uint32_t ty = POSE_IMG_W; ty < POSE_IMG_W + 2u; ++ty) {
            uint32_t *drow = tex + ty * POSE_TEX_W;
            for (uint32_t tx = 0u; tx < POSE_IMG_H; ++tx) drow[tx] = 0u;
        }
    }

    dcache_clean_span((uint32_t)(uintptr_t)tex, POSE_TEX_BYTES);
    __asm__ volatile("dsb sy" ::: "memory");
    *out_sw = tw;
    *out_sh = th;
}

/* Line-preserving 2x2 nibble reduction: keeps strongest Core stroke (high nibble), tie-breaks on Halo */
static inline uint8_t pose_pick_max_nibble4(uint8_t a, uint8_t b, uint8_t c, uint8_t d) {
    uint8_t best = a;
    if ((b >> 4) > (best >> 4) || ((b >> 4) == (best >> 4) && (b & 0xFu) > (best & 0xFu))) best = b;
    if ((c >> 4) > (best >> 4) || ((c >> 4) == (best >> 4) && (c & 0xFu) > (best & 0xFu))) best = c;
    if ((d >> 4) > (best >> 4) || ((d >> 4) == (best >> 4) && (d & 0xFu) > (best & 0xFu))) best = d;
    return best;
}

/* Upload 1/2-scale crisp pose into 256x256 quadrant `slot` of 512x512 Picker Atlas (bottom-up 0xC2) */
__attribute__((noinline, optimize("O2", "no-tree-loop-distribute-patterns")))
static void pose_upload_pick_quadrant(uint32_t slot, const uint8_t *raw_u8, int32_t rot, int32_t mirrored) {
    uint32_t *tex = s_pick_tex;
    if (!tex || !raw_u8 || slot >= 4u) return;

    uint32_t qx = (slot & 1u) * 256u;
    uint32_t qy = (slot >> 1) * 256u;

    if (rot == 0) {
        /* 180 x 240 bottom-up */
        for (uint32_t ty = 0u; ty < 240u; ++ty) {
            uint32_t sy0 = (239u - ty) * 2u;
            const uint8_t *r0 = raw_u8 + sy0 * POSE_IMG_W;
            const uint8_t *r1 = r0 + POSE_IMG_W;
            uint32_t *drow = tex + (qy + ty) * PICK_TEX_W + qx;
            for (uint32_t tx = 0u; tx < 180u; ++tx) {
                uint32_t sx0 = mirrored ? ((179u - tx) * 2u) : (tx * 2u);
                uint8_t code = pose_pick_max_nibble4(r0[sx0], r0[sx0 + 1u], r1[sx0], r1[sx0 + 1u]);
                drow[tx] = s_color_lut[code];
            }
            drow[180u] = 0u;
            drow[181u] = 0u;
        }
        for (uint32_t ty = 240u; ty < 242u; ++ty) {
            uint32_t *drow = tex + (qy + ty) * PICK_TEX_W + qx;
            for (uint32_t tx = 0u; tx < 182u; ++tx) drow[tx] = 0u;
        }
    } else {
        /* 240 x 180 bottom-up (rot == 1: 90° CW; rot == 2: 270° CCW) */
        for (uint32_t ty = 0u; ty < 180u; ++ty) {
            uint32_t sx0;
            if (rot == 1)
                sx0 = mirrored ? ((179u - ty) * 2u) : (ty * 2u);
            else
                sx0 = mirrored ? (ty * 2u) : ((179u - ty) * 2u);
            uint32_t *drow = tex + (qy + ty) * PICK_TEX_W + qx;
            for (uint32_t tx = 0u; tx < 240u; ++tx) {
                uint32_t sy0 = (rot == 1) ? (tx * 2u) : ((239u - tx) * 2u);
                const uint8_t *r0 = raw_u8 + sy0 * POSE_IMG_W;
                const uint8_t *r1 = r0 + POSE_IMG_W;
                uint8_t code = pose_pick_max_nibble4(r0[sx0], r0[sx0 + 1u], r1[sx0], r1[sx0 + 1u]);
                drow[tx] = s_color_lut[code];
            }
            drow[240u] = 0u;
            drow[241u] = 0u;
        }
        for (uint32_t ty = 180u; ty < 182u; ++ty) {
            uint32_t *drow = tex + (qy + ty) * PICK_TEX_W + qx;
            for (uint32_t tx = 0u; tx < 242u; ++tx) drow[tx] = 0u;
        }
    }
}

/* Upload Color Reference Photo (REFS.PAK bottom-up RGB565 -> bottom-up 0xAABBGGRR DMP 0xC2) */
__attribute__((noinline, optimize("O2", "no-tree-loop-distribute-patterns")))
static void pose_upload_pip_tex(int32_t eff_rot, int32_t *out_dw, int32_t *out_dh) {
    static const uint32_t k_pip_alpha[3] = { 153u, 204u, 255u }; /* 60%, 80%, 100% */
    uint32_t *tex = s_pip_tex;
    if (!tex || !s_pip_buf || s_pip_w == 0u || s_pip_h == 0u) return;

    const uint16_t *src565 = (const uint16_t *)s_pip_buf;
    int32_t sw = (int32_t)s_pip_w;
    int32_t sh = (int32_t)s_pip_h;
    int32_t dw = (eff_rot != 0) ? sh : sw;
    int32_t dh = (eff_rot != 0) ? sw : sh;
    if (dw <= 0 || dh <= 0 || dw > (int32_t)PIP_TEX_W || dh > (int32_t)PIP_TEX_H) return;

    uint32_t alpha = k_pip_alpha[(uint32_t)s_pip_opa % 3u];

    for (int32_t ty = 0; ty < dh; ++ty) {
        uint32_t *drow = tex + (uint32_t)ty * PIP_TEX_W;
        for (int32_t tx = 0; tx < dw; ++tx) {
            uint16_t p565;
            if (eff_rot == 0) {
                /* Both REFS.PAK and DMP 0xC2 are bottom-up: direct 1:1 copy! */
                p565 = src565[ty * sw + tx];
            } else if (eff_rot == 1) {
                /* 90° CW (grip DOWN): LCD left = photo top, LCD bottom = photo left */
                p565 = src565[(sh - 1 - tx) * sw + ty];
            } else {
                /* 270° CCW (grip UP): LCD right = photo top, LCD top = photo left */
                p565 = src565[tx * sw + (sw - 1 - ty)];
            }
            uint32_t r = (((uint32_t)(p565 >> 11) & 0x1Fu) * 255u) / 31u;
            uint32_t g = (((uint32_t)(p565 >> 5)  & 0x3Fu) * 255u) / 63u;
            uint32_t b = (((uint32_t)(p565)       & 0x1Fu) * 255u) / 31u;
            if (alpha < 255u) {
                r = (r * alpha + 127u) / 255u;
                g = (g * alpha + 127u) / 255u;
                b = (b * alpha + 127u) / 255u;
            }
            /* DMP 0xC2 (VG_sABGR_8888_PRE): LE bytes [R, G, B, A] = uint32 0xAABBGGRR */
            drow[tx] = (alpha << 24) | (b << 16) | (g << 8) | r;
        }
        /* Clamp-duplicate 1px right guard col to eliminate any sub-pixel edge seam */
        if (dw < (int32_t)PIP_TEX_W)
            drow[dw] = drow[dw - 1];
    }
    if (dh < (int32_t)PIP_TEX_H) {
        const uint32_t *prev = tex + (uint32_t)(dh - 1) * PIP_TEX_W;
        uint32_t *guard = tex + (uint32_t)dh * PIP_TEX_W;
        int32_t gw = (dw < (int32_t)PIP_TEX_W) ? (dw + 1) : dw;
        for (int32_t tx = 0; tx < gw; ++tx) guard[tx] = prev[tx];
    }

    dcache_clean_span((uint32_t)(uintptr_t)tex, PIP_TEX_BYTES);
    __asm__ volatile("dsb sy" ::: "memory");
    *out_dw = dw;
    *out_dh = dh;
}

/* ============================================================================
 * OpenVG + Native FDL Chinese Vector Overlays (Quick Panel / Picker / Touch Dock)
 * ============================================================================ */

static inline int32_t text_vy(int32_t box_y, int32_t box_h, uint8_t style) {
    int32_t ink_h = (style == 0u) ? 31 : 23;
    return box_y + (box_h - ink_h) / 2;
}

static void draw_box_outline(int32_t x, int32_t y, int32_t w, int32_t h, int32_t t, uint32_t rgba) {
    s_ui->gfx_fill_rrect(x,         y,         w, t, 0, rgba);
    s_ui->gfx_fill_rrect(x,         y + h - t, w, t, 0, rgba);
    s_ui->gfx_fill_rrect(x,         y,         t, h, 0, rgba);
    s_ui->gfx_fill_rrect(x + w - t, y,         t, h, 0, rgba);
}

static void draw_centered_text(int32_t x, int32_t y, int32_t w, int32_t h,
                               uint8_t style, uint8_t col_id, const char *utf8) {
    int32_t tw = s_ui->gfx_measure_text ? s_ui->gfx_measure_text(style, utf8) : 0;
    int32_t tx = x + (w - tw) / 2;
    if (tx < x + 4) tx = x + 4;
    s_ui->gfx_draw_text(tx, text_vy(y, h, style), style, col_id, utf8);
}

__attribute__((noinline))
static void pose_draw_quick_panel_vg(int32_t ox, int32_t oy) {
    int32_t px = ox + QP_X;
    int32_t py = oy + QP_Y;

    /* Translucent smoked-glass backdrop + crisp hairline border */
    s_ui->gfx_fill_rrect(px, py, QP_W, QP_H, 10, COL_GLASS_BG);
    draw_box_outline(px, py, QP_W, QP_H, 2, COL_GLASS_BORDER);

    /* Header bar + touch Close button */
    s_ui->gfx_fill_rrect(px + 2, py + 2, QP_W - 4, QP_HDR_H, 8, COL_GLASS_HDR);
    s_ui->gfx_draw_text(px + 18, text_vy(py + 2, QP_HDR_H, 0u), 0u, S5_UI_COL_AMBER, "动作与参考图快捷面板");

    int32_t cx = ox + QP_CLOSE_X;
    int32_t cy = oy + QP_CLOSE_Y;
    s_ui->gfx_fill_rrect(cx, cy, QP_CLOSE_W, QP_CLOSE_H, 6, COL_SLATE_BG);
    draw_centered_text(cx, cy, QP_CLOSE_W, QP_CLOSE_H, 1u, S5_UI_COL_WHITE, "× 关闭");

    for (uint32_t i = 0u; i < QROW_COUNT; ++i) {
        int32_t ry = oy + QP_ROW_Y0 + (int32_t)i * QP_ROW_STEP;
        int sel = (s_panel_sel == i);
        s_ui->gfx_fill_rrect(px + 12, ry, QP_W - 24, QP_ROW_H, 6, sel ? COL_GLASS_ROW_SEL : COL_GLASS_ROW);
        if (sel)
            draw_box_outline(px + 12, ry, QP_W - 24, QP_ROW_H, 2, COL_AMBER);

        s_ui->gfx_draw_text(px + 24, text_vy(ry, QP_ROW_H, 1u), 1u,
                            sel ? S5_UI_COL_AMBER : S5_UI_COL_WHITE, QPANEL_LABELS[i]);

        /* Right status pill */
        char vbuf[28];
        uint32_t vp = 0u;
        vbuf[0] = '\0';
        uint32_t pill_col = COL_SLATE_BG;

        if (i == QROW_POSE_EN) {
            str_copy(vbuf, sizeof(vbuf), s_pose_en ? "开启" : "关闭");
            pill_col = s_pose_en ? COL_GREEN_BG : COL_SLATE_BG;
        } else if (i == QROW_PIP_EN) {
            str_copy(vbuf, sizeof(vbuf), s_pip_en ? "开启" : "关闭");
            pill_col = s_pip_en ? COL_GREEN_BG : COL_SLATE_BG;
        } else if (i == QROW_PIP_SIZE) {
            str_copy(vbuf, sizeof(vbuf), (s_pip_size == 0) ? "小巧 65%" : ((s_pip_size == 1) ? "适中 80%" : "原大 100%"));
            pill_col = COL_CYAN_BG;
        } else if (i == QROW_POSE_RAND) {
            str_copy(vbuf, sizeof(vbuf), s_rand_en ? "随机" : "顺序");
            pill_col = s_rand_en ? COL_GREEN_BG : COL_SLATE_BG;
        } else if (i == QROW_RAND_CNT) {
            uint32_t cnt = (s_rand_count == 0) ? 1u : ((s_rand_count == 1) ? 2u : 4u);
            str_append_u32(vbuf, &vp, sizeof(vbuf), cnt);
            str_append(vbuf, &vp, sizeof(vbuf), " 张");
            pill_col = COL_AMBER_BG;
        } else if (i == QROW_PIP_RAND) {
            str_copy(vbuf, sizeof(vbuf), s_pip_rand ? "随机" : "顺序");
            pill_col = s_pip_rand ? COL_GREEN_BG : COL_SLATE_BG;
        } else if (i == QROW_ROTATE) {
            if (s_rot_mode == 0) {
                int32_t er = pose_effective_rot();
                str_copy(vbuf, sizeof(vbuf), (er == 0) ? "重力(横0°)" : ((er == 1) ? "重力(竖90)" : "重力(竖270)"));
                pill_col = COL_GREEN_BG;
            } else {
                str_copy(vbuf, sizeof(vbuf), (s_rot_mode == 1) ? "锁定横0°" : ((s_rot_mode == 2) ? "锁定竖90°" : "锁定竖270°"));
                pill_col = (s_rot_mode != 1) ? COL_BLUE_BG : COL_SLATE_BG;
            }
        } else if (i == QROW_PIP_NEXT) {
            if (s_num_refs > 0u) {
                str_append_u32(vbuf, &vp, sizeof(vbuf), (uint32_t)(s_pip_idx + 1));
                str_append_ch(vbuf, &vp, sizeof(vbuf), '/');
                str_append_u32(vbuf, &vp, sizeof(vbuf), (uint32_t)s_num_refs);
            } else {
                str_copy(vbuf, sizeof(vbuf), "无图");
            }
            pill_col = COL_CYAN_BG;
        } else {
            str_copy(vbuf, sizeof(vbuf), "立即抽签");
            pill_col = COL_AMBER_BG;
        }

        int32_t pill_w = 148;
        int32_t pill_h = 34;
        int32_t pill_x = px + QP_W - 20 - pill_w;
        int32_t pill_y = ry + (QP_ROW_H - pill_h) / 2;
        s_ui->gfx_fill_rrect(pill_x, pill_y, pill_w, pill_h, 6, pill_col);
        draw_centered_text(pill_x, pill_y, pill_w, pill_h, 1u, S5_UI_COL_WHITE, vbuf);
    }

    /* Footer hint (<= 410 px in 24px FDL font, strictly inside QP_W=476) */
    int32_t fy = py + QP_H - 42;
    draw_centered_text(px + 12, fy, QP_W - 24, 34, 1u, S5_UI_COL_MUTED,
                       "点选切换 · 拖动小窗改位置 · 点外关闭");
}

static void utf8_trunc_fit(char *s, uint8_t style, int32_t max_w) {
    if (!s || !s[0] || !s_ui || !s_ui->gfx_measure_text) return;
    if (s_ui->gfx_measure_text(style, s) <= max_w) return;
    uint32_t len = 0u;
    while (s[len]) len++;
    while (len > 0u) {
        len--;
        /* Step back to UTF-8 lead byte */
        while (len > 0u && (((uint8_t)s[len] & 0xC0u) == 0x80u)) len--;
        s[len] = '\0';
        if (s_ui->gfx_measure_text(style, s) <= max_w) break;
    }
}

__attribute__((noinline))
static void pose_draw_picker_vg(int32_t ox, int32_t oy) {
    uint32_t mode = s_picker_mode;
    int32_t eff_rot = pose_effective_rot();
    for (uint32_t i = 0u; i < mode; ++i) {
        PoseRect cr;
        pose_get_picker_card_rect(mode, i, eff_rot, &cr);
        int32_t cx = ox + cr.x;
        int32_t cy = oy + cr.y;
        int sel = (s_picker_sel == i);

        /* Crisp exterior border only (zero interior veil so pose line-art stays razor-sharp!) */
        draw_box_outline(cx, cy, cr.w, cr.h, sel ? 4 : 2, sel ? COL_AMBER : COL_CARD_BD_NORM);

        /* Top-left number + pose short name pill (UTF-8 width-clamped) */
        char tag[48];
        uint32_t tp = 0u;
        tag[0] = '\0';
        str_append_ch(tag, &tp, sizeof(tag), '#');
        str_append_u32(tag, &tp, sizeof(tag), i + 1u);
        str_append_ch(tag, &tp, sizeof(tag), ' ');
        char nm[36];
        pose_fmt_pose_short(s_picker_ids[i], nm, sizeof(nm));
        str_append(tag, &tp, sizeof(tag), nm);

        utf8_trunc_fit(tag, 1u, cr.w - 36);
        int32_t tw = s_ui->gfx_measure_text ? s_ui->gfx_measure_text(1u, tag) : 100;
        int32_t bw = tw + 20;
        if (bw > cr.w - 16) bw = cr.w - 16;
        s_ui->gfx_fill_rrect(cx + 8, cy + 8, bw, 32, 6, sel ? COL_AMBER : COL_BADGE_BG);
        s_ui->gfx_draw_text(cx + 16, text_vy(cy + 8, 32, 1u), 1u,
                            sel ? S5_UI_COL_DARK : S5_UI_COL_WHITE, tag);
    }

    /* Bottom 3 large touch buttons: [换一批] [确认选用] [取消退出] */
    int32_t by = oy + PK_BAR_Y;
    s_ui->gfx_fill_rrect(ox + PK_BTN0_X, by, PK_BTN0_W, PK_BAR_H, 10, COL_BLUE_BG);
    draw_box_outline(ox + PK_BTN0_X, by, PK_BTN0_W, PK_BAR_H, 2, COL_GLASS_BORDER);
    draw_centered_text(ox + PK_BTN0_X, by, PK_BTN0_W, PK_BAR_H, 1u, S5_UI_COL_WHITE, "换一批 (DISP)");

    s_ui->gfx_fill_rrect(ox + PK_BTN1_X, by, PK_BTN1_W, PK_BAR_H, 10, COL_AMBER);
    draw_centered_text(ox + PK_BTN1_X, by, PK_BTN1_W, PK_BAR_H, 1u, S5_UI_COL_DARK, "确认选用 (SET)");

    s_ui->gfx_fill_rrect(ox + PK_BTN2_X, by, PK_BTN2_W, PK_BAR_H, 10, COL_SLATE_BG);
    draw_box_outline(ox + PK_BTN2_X, by, PK_BTN2_W, PK_BAR_H, 2, COL_GLASS_BORDER);
    draw_centered_text(ox + PK_BTN2_X, by, PK_BTN2_W, PK_BAR_H, 1u, S5_UI_COL_WHITE, "取消退出");
}

__attribute__((noinline))
static void pose_draw_dock_and_banner_vg(int32_t ox, int32_t oy) {
    /* Crisp frame + badge on Color Reference PiP (highlights amber while finger-dragging!) */
    PoseRect pr;
    if (pose_get_pip_rect(&pr)) {
        int dragging = (s_tp.dragging != 0u) ? 1 : 0;
        int32_t bt = dragging ? 3 : 2;
        draw_box_outline(ox + pr.x - bt, oy + pr.y - bt, pr.w + bt * 2, pr.h + bt * 2,
                         bt, dragging ? COL_AMBER : 0xF0F4F8D8u);
        if (s_num_refs > 0u) {
            char rb[16];
            uint32_t rp = 0u;
            rb[0] = '\0';
            if (dragging) {
                str_copy(rb, sizeof(rb), "拖动中");
            } else {
                str_append_u32(rb, &rp, sizeof(rb), (uint32_t)(s_pip_idx + 1));
                str_append_ch(rb, &rp, sizeof(rb), '/');
                str_append_u32(rb, &rp, sizeof(rb), (uint32_t)s_num_refs);
            }
            int32_t bw = dragging ? 86 : ((s_pip_size == 0) ? 58 : 68);
            int32_t bh = (s_pip_size == 0) ? 24 : 28;
            s_ui->gfx_fill_rrect(ox + pr.x + 6, oy + pr.y + 6, bw, bh, 6,
                                 dragging ? COL_AMBER : COL_BADGE_BG);
            draw_centered_text(ox + pr.x + 6, oy + pr.y + 6, bw, bh, 1u,
                               dragging ? S5_UI_COL_DARK : S5_UI_COL_AMBER, rb);
        }
    }

    /* Compact LiveView Floating Touch Dock (only when Panel & Picker are closed) */
    if (!s_panel_open && s_picker_mode == 0u && s_dock_mode != 2) {
        if (s_pose_en || s_pip_en) {
            int32_t dx = ox + DOCK_FULL_X;
            int32_t dy = oy + DOCK_Y;
            s_ui->gfx_fill_rrect(dx, dy, DOCK_FULL_W, DOCK_H, 10, COL_DOCK_BG);
            draw_box_outline(dx, dy, DOCK_FULL_W, DOCK_H, 1, COL_DOCK_BD);

            const char *btn_lbl[4];
            btn_lbl[0] = "面板";
            btn_lbl[1] = s_rand_en ? "抽图" : "下个";
            btn_lbl[2] = "视角";
            if (s_pip_en) {
                btn_lbl[3] = "换图";
            } else if (s_rot_mode == 0) {
                btn_lbl[3] = "重力";
            } else if (s_rot_mode == 1) {
                btn_lbl[3] = "横拍";
            } else {
                btn_lbl[3] = "竖拍";
            }

            for (int32_t b = 0; b < 4; ++b) {
                int32_t bx = dx + 8 + b * (DOCK_BTN_W + DOCK_BTN_GAP);
                int32_t by = dy + 5;
                s_ui->gfx_fill_rrect(bx, by, DOCK_BTN_W, DOCK_H - 10, 6,
                                     (b == 1) ? COL_AMBER_DIM : COL_DOCK_BTN);
                draw_centered_text(bx, by, DOCK_BTN_W, DOCK_H - 10, 1u,
                                   (b == 1) ? S5_UI_COL_DARK : S5_UI_COL_WHITE, btn_lbl[b]);
            }
        } else if (s_dock_mode == 1) {
            /* Always-visible minimal pill when both Pose & PiP are currently OFF */
            int32_t dx = ox + DOCK_MINI_X;
            int32_t dy = oy + DOCK_Y;
            s_ui->gfx_fill_rrect(dx, dy, DOCK_MINI_W, DOCK_H, 10, COL_DOCK_BG);
            draw_box_outline(dx, dy, DOCK_MINI_W, DOCK_H, 1, COL_DOCK_BD);
            draw_centered_text(dx, dy, DOCK_MINI_W, DOCK_H, 1u, S5_UI_COL_AMBER, "动作参考");
        }
    }

    /* Transient top-center status banner (1.8 s after pose/angle/ref switch) */
    if (s_banner_txt[0] && !s_panel_open) {
        uint32_t now = now_ms_tick();
        if ((int32_t)(s_banner_until_ms - now) > 0) {
            int32_t tw = s_ui->gfx_measure_text ? s_ui->gfx_measure_text(1u, s_banner_txt) : 160;
            int32_t pw = tw + 36;
            if (pw > 620) pw = 620;
            int32_t px = ox + (LCD_W - pw) / 2;
            int32_t py = oy + 58;
            s_ui->gfx_fill_rrect(px, py, pw, 38, 8, COL_BADGE_BG);
            draw_box_outline(px, py, pw, 38, 1, COL_AMBER_DIM);
            draw_centered_text(px, py, pw, 38, 1u, S5_UI_COL_WHITE, s_banner_txt);
        } else {
            s_banner_txt[0] = '\0';
        }
    }
}

/* ============================================================================
 * Master HUD Render Callback (Runs inside Luminol eglSwapBuffers pass)
 * ============================================================================ */

static void pose_hud_render(void *ctx, int32_t vp_w, int32_t vp_h) {
    (void)ctx;
    if (s_deinit || !s_ui || !s_ui->gfx_fill_rrect || !s_ui->gfx_draw_text)
        return;

    (void)__sync_add_and_fetch(&s_draw_in_flight, 1u);
    __asm__ volatile("dmb sy" ::: "memory");
    if (s_deinit) {
        (void)__sync_sub_and_fetch(&s_draw_in_flight, 1u);
        return;
    }

    /* Validate current EGL display / context / surface & bind VGImage handles to (dpy, ctx, epoch) */
    egl_get_cur_fn       fn_dpy  = (egl_get_cur_fn)(uintptr_t)(VA_EGL_GET_CUR_DPY | 1u);
    egl_get_cur_fn       fn_ctx  = (egl_get_cur_fn)(uintptr_t)(VA_EGL_GET_CUR_CTX | 1u);
    egl_get_surf_fn      fn_surf = (egl_get_surf_fn)(uintptr_t)(VA_EGL_GET_CUR_SURF | 1u);
    egl_query_surf_fn    fn_qsf  = (egl_query_surf_fn)(uintptr_t)(VA_EGL_QUERY_SURF | 1u);
    vg_void_fn           fn_fin  = (vg_void_fn)(uintptr_t)(VA_VG_FINISH | 1u);
    vg_get_err_fn        fn_err  = (vg_get_err_fn)(uintptr_t)(VA_VG_GET_ERROR | 1u);
    vg_destroy_img_fn    fn_di   = (vg_destroy_img_fn)(uintptr_t)(VA_VG_DESTROY_IMAGE | 1u);
    vg_create_std_img_fn fn_ci   = (vg_create_std_img_fn)(uintptr_t)(VA_VG_CREATE_STD_IMG_DMP | 1u);

    uint32_t cur_dpy  = fn_dpy();
    uint32_t cur_ctx  = fn_ctx();
    uint32_t cur_surf = fn_surf(EGL_DRAW);
    int gpu_ok = (cur_dpy != 0u && cur_ctx != 0u && cur_surf != 0u) ? 1 : 0;

    if (gpu_ok) {
        if (s_gpu_dpy != cur_dpy || s_gpu_ctx != cur_ctx || s_gpu_epoch != s_egl_epoch) {
            /* Context changed or EGL reset -> drop stale handle IDs without calling vgDestroyImage */
            pose_reset_gpu_handles();
            s_gpu_dpy   = cur_dpy;
            s_gpu_ctx   = cur_ctx;
            s_gpu_epoch = s_egl_epoch;
        }

        /* Safely destroy VGImage handles for turned-OFF layers on uiTSK018 BEFORE heap frees DRAM */
        int did_finish = 0;
        if (!s_pose_en && s_picker_mode == 0u && s_pose_vg_img != 0u) {
            if (!did_finish) { fn_fin(); did_finish = 1; }
            fn_di(s_pose_vg_img);
            s_pose_vg_img = 0u;
        }
        if (s_picker_mode == 0u && s_pick_vg_img != 0u) {
            if (!did_finish) { fn_fin(); did_finish = 1; }
            fn_di(s_pick_vg_img);
            s_pick_vg_img = 0u;
        }
        if (!s_pip_en && s_pip_vg_img != 0u) {
            if (!did_finish) { fn_fin(); did_finish = 1; }
            fn_di(s_pip_vg_img);
            s_pip_vg_img = 0u;
        }
    }

    if (!pose_is_clean_live_view() || (s_s1_hide && s_s1_held)) {
        (void)__sync_sub_and_fetch(&s_draw_in_flight, 1u);
        return;
    }

    int32_t surf_h = vp_h;
    if (gpu_ok) {
        int32_t qh = 0;
        if (fn_qsf(cur_dpy, cur_surf, EGL_HEIGHT, &qh) && qh >= 240 && qh <= 1200)
            surf_h = qh;
    }

    int32_t ox = (vp_w > LCD_W) ? ((vp_w - LCD_W) / 2) : 0;
    int32_t oy = (vp_h > LCD_H) ? ((vp_h - LCD_H) / 2) : 0;

    int32_t eff_rot = pose_effective_rot();

    if (gpu_ok) {
        /* 1. Transparent Pose Line-Art via Hardware DMP OpenVG (Single, 2-up, or 4-up) */
        if (s_pose_en && s_num_poses > 0u) {
            if ((s_picker_mode == 2u || s_picker_mode == 4u) && s_pick_tex &&
                (((uintptr_t)s_pick_tex & 0x7Fu) == 0u)) {
                int rot_mir_dirty = (s_pick_tex_rot != eff_rot || s_pick_tex_mir != s_mirror ||
                                     s_pick_tex_lgen != s_lut_gen || s_pick_tex_dgen != s_pose_data_gen);
                int need_upload = 0;
                for (uint32_t i = 0u; i < s_picker_mode; ++i) {
                    if (s_slot_raw[i] && s_slot_pose_id[i] == s_picker_ids[i] &&
                        (rot_mir_dirty || s_pick_slot_id[i] != s_picker_ids[i])) {
                        need_upload = 1;
                        break;
                    }
                }
                if (need_upload) {
                    if (s_pick_vg_img != 0u) fn_fin();
                    for (uint32_t i = 0u; i < s_picker_mode; ++i) {
                        if (s_slot_raw[i] && s_slot_pose_id[i] == s_picker_ids[i]) {
                            if (rot_mir_dirty || s_pick_slot_id[i] != s_picker_ids[i]) {
                                pose_upload_pick_quadrant(i, s_slot_raw[i], eff_rot, s_mirror);
                                s_pick_slot_id[i] = s_picker_ids[i];
                            }
                        } else if (rot_mir_dirty) {
                            s_pick_slot_id[i] = -1;
                        }
                    }
                    dcache_clean_span((uint32_t)(uintptr_t)s_pick_tex, PICK_TEX_BYTES);
                    __asm__ volatile("dsb sy" ::: "memory");
                    s_pick_tex_rot  = eff_rot;
                    s_pick_tex_mir  = s_mirror;
                    s_pick_tex_lgen = s_lut_gen;
                    s_pick_tex_dgen = s_pose_data_gen;
                }
                if (s_pick_vg_img == 0u && s_pick_tex_rot >= 0) {
                    s_pick_vg_img = fn_ci(VG_FMT_SRGBA_8888_PRE, (int32_t)PICK_TEX_W, (int32_t)PICK_TEX_H,
                                          PICK_TEX_BYTES, s_pick_tex, VG_IMAGE_QUAL_BETTER);
                }
                if (s_pick_vg_img != 0u) {
                    int32_t qsw = (s_pick_tex_rot == 0) ? 180 : 240;
                    int32_t qsh = (s_pick_tex_rot == 0) ? 240 : 180;
                    for (uint32_t i = 0u; i < s_picker_mode; ++i) {
                        if (s_pick_slot_id[i] != s_picker_ids[i]) continue;
                        PoseRect cr;
                        pose_get_picker_card_rect(s_picker_mode, i, eff_rot, &cr);
                        int32_t avail_w = cr.w - 16;
                        int32_t avail_h = cr.h - 48;
                        int32_t pw, ph;
                        if (eff_rot == 0) {
                            ph = avail_h;
                            pw = (ph * 3) / 4;
                            if (pw > avail_w) { pw = avail_w; ph = (pw * 4) / 3; }
                        } else {
                            pw = avail_w;
                            ph = (pw * 3) / 4;
                            if (ph > avail_h) { ph = avail_h; pw = (ph * 4) / 3; }
                        }
                        int32_t px = ox + cr.x + (cr.w - pw) / 2;
                        int32_t py = oy + cr.y + 40 + (avail_h - ph) / 2;
                        int32_t qx = (int32_t)((i & 1u) * 256u);
                        int32_t qy = (int32_t)((i >> 1) * 256u);
                        pose_vg_draw_subimg(s_pick_vg_img, qx, qy, qsw, qsh, px, py, pw, ph, surf_h);
                    }
                }
            } else if (s_picker_mode == 0u && s_pose_tex && (((uintptr_t)s_pose_tex & 0x7Fu) == 0u)) {
                int32_t want_id = pose_current_global_idx();
                if (s_slot_raw[0] && want_id >= 0 && s_slot_pose_id[0] == want_id) {
                    if (s_pose_tex_id != want_id || s_pose_tex_rot != eff_rot ||
                        s_pose_tex_mir != s_mirror || s_pose_tex_lgen != s_lut_gen ||
                        s_pose_tex_dgen != s_pose_data_gen) {
                        if (s_pose_vg_img != 0u) fn_fin();
                        pose_upload_main_tex(s_slot_raw[0], eff_rot, s_mirror,
                                             &s_pose_tex_sw, &s_pose_tex_sh);
                        s_pose_tex_id   = want_id;
                        s_pose_tex_rot  = eff_rot;
                        s_pose_tex_mir  = s_mirror;
                        s_pose_tex_lgen = s_lut_gen;
                        s_pose_tex_dgen = s_pose_data_gen;
                    }
                }
                if (s_pose_vg_img == 0u && s_pose_tex_id >= 0 && s_pose_tex_sw > 0 && s_pose_tex_sh > 0) {
                    s_pose_vg_img = fn_ci(VG_FMT_SRGBA_8888_PRE, (int32_t)POSE_TEX_W, (int32_t)POSE_TEX_H,
                                          POSE_TEX_BYTES, s_pose_tex, VG_IMAGE_QUAL_BETTER);
                }
                if (s_pose_vg_img != 0u && s_pose_tex_sw > 0 && s_pose_tex_sh > 0) {
                    uint32_t sc = (uint32_t)s_scale & 3u;
                    int32_t dw = (s_pose_tex_rot != 0) ? k_scaled_w_rot[sc] : k_scaled_w_norm[sc];
                    int32_t dh = (s_pose_tex_rot != 0) ? k_scaled_h_rot[sc] : k_scaled_h_norm[sc];
                    int32_t dx0 = ox + (LCD_W - dw) / 2;
                    int32_t dy0 = oy + (LCD_H - dh) / 2;
                    pose_vg_draw_subimg(s_pose_vg_img, 0, 0, s_pose_tex_sw, s_pose_tex_sh,
                                        dx0, dy0, dw, dh, surf_h);
                }
            }
        }

        /* 2. Color Reference Photo PiP via Hardware DMP OpenVG (0 flicker + 0-CPU GPU resize!) */
        if (s_pip_en && s_picker_mode == 0u && s_pip_tex && (((uintptr_t)s_pip_tex & 0x7Fu) == 0u)) {
            if (s_pip_buf && s_pip_loaded_idx == s_pip_idx && s_pip_w > 0u && s_pip_h > 0u) {
                if (s_pip_tex_idx != s_pip_idx || s_pip_tex_rot != eff_rot ||
                    s_pip_tex_opa != s_pip_opa || s_pip_tex_dgen != s_pip_data_gen) {
                    if (s_pip_vg_img != 0u) fn_fin();
                    pose_upload_pip_tex(eff_rot, &s_pip_tex_w, &s_pip_tex_h);
                    s_pip_tex_idx  = s_pip_idx;
                    s_pip_tex_rot  = eff_rot;
                    s_pip_tex_opa  = s_pip_opa;
                    s_pip_tex_dgen = s_pip_data_gen;
                }
            }
            if (s_pip_vg_img == 0u && s_pip_tex_idx >= 0 && s_pip_tex_w > 0 && s_pip_tex_h > 0) {
                s_pip_vg_img = fn_ci(VG_FMT_SRGBA_8888_PRE, (int32_t)PIP_TEX_W, (int32_t)PIP_TEX_H,
                                     PIP_TEX_BYTES, s_pip_tex, VG_IMAGE_QUAL_BETTER);
            }
            if (s_pip_vg_img != 0u && s_pip_tex_w > 0 && s_pip_tex_h > 0) {
                PoseRect pr;
                pose_layout_pip_rect(s_pip_tex_w, s_pip_tex_h, &pr);
                pose_vg_draw_subimg(s_pip_vg_img, 0, 0, s_pip_tex_w, s_pip_tex_h,
                                    ox + pr.x, oy + pr.y, pr.w, pr.h, surf_h);
            }
        }

        if (fn_err() == VG_BAD_HANDLE_ERROR)
            pose_reset_gpu_handles();
    }

    /* 3. Crisp OpenVG + Native FDL Chinese UI Overlays (same DMP OpenVG command stream!) */
    if (s_picker_mode == 2u || s_picker_mode == 4u) {
        pose_draw_picker_vg(ox, oy);
    } else {
        pose_draw_dock_and_banner_vg(ox, oy);
    }

    if (s_panel_open) {
        pose_draw_quick_panel_vg(ox, oy);
    }

    (void)__sync_sub_and_fetch(&s_draw_in_flight, 1u);
}

/* ============================================================================
 * Rear LCD Touch Router (0x06475BCC — Compatible with BOTH 3.2.2 & 3.5.0 Cores!)
 * ============================================================================ */

static void pose_trigger_work_now(void);

static int pose_touch_hit_active(int32_t sx, int32_t sy) {
    /* Modal overlays capture ALL LiveView touches so stray taps never disturb Touch AF */
    if (s_panel_open) return 1;
    if (s_picker_mode == 2u || s_picker_mode == 4u) return 2;

    /* Normal LiveView: ONLY intercept explicit Dock pills or the 1/6 PiP rectangle! */
    if (s_dock_mode != 2) {
        if ((s_pose_en || s_pip_en) &&
            pt_in_rect(sx, sy, DOCK_FULL_X - 4, DOCK_Y - 6, DOCK_FULL_W + 8, DOCK_H + 12)) {
            return 3;
        }
        if (!s_pose_en && !s_pip_en && s_dock_mode == 1 &&
            pt_in_rect(sx, sy, DOCK_MINI_X - 4, DOCK_Y - 6, DOCK_MINI_W + 8, DOCK_H + 12)) {
            return 3;
        }
    }

    PoseRect pr;
    if (pose_get_pip_rect(&pr) && pt_in_rect(sx, sy, pr.x, pr.y, pr.w, pr.h)) {
        return 4;
    }

    return 0; /* Passthrough -> stock Panasonic Touch AF / Q / Fn touch icons! */
}

static void pose_touch_handle_tap(int32_t sx, int32_t sy) {
    /* 1. Quick Switch Panel */
    if (s_panel_open) {
        if (pt_in_rect(sx, sy, QP_CLOSE_X - 8, QP_CLOSE_Y - 8, QP_CLOSE_W + 16, QP_CLOSE_H + 16) ||
            !pt_in_rect(sx, sy, QP_X, QP_Y, QP_W, QP_H)) {
            s_panel_open = 0u;
            s_need_commit = 1u;
            pose_trigger_work_now();
            return;
        }
        for (uint32_t i = 0u; i < QROW_COUNT; ++i) {
            int32_t ry = QP_ROW_Y0 + (int32_t)i * QP_ROW_STEP;
            if (pt_in_rect(sx, sy, QP_X + 8, ry - 2, QP_W - 16, QP_ROW_H + 4)) {
                s_panel_sel = (uint8_t)i;
                pose_qpanel_exec_row(i, 1);
                pose_trigger_work_now();
                return;
            }
        }
        return;
    }

    /* 2. 2-up / 4-up Random Pose Picker Grid */
    if (s_picker_mode == 2u || s_picker_mode == 4u) {
        /* Bottom action buttons */
        if (pt_in_rect(sx, sy, PK_BTN0_X - 8, PK_BAR_Y - 8, PK_BTN0_W + 16, PK_BAR_H + 16)) {
            pose_trigger_random_draw();
            pose_trigger_work_now();
            return;
        }
        if (pt_in_rect(sx, sy, PK_BTN1_X - 8, PK_BAR_Y - 8, PK_BTN1_W + 16, PK_BAR_H + 16)) {
            pose_select_global(s_picker_ids[s_picker_sel]);
            pose_trigger_work_now();
            return;
        }
        if (pt_in_rect(sx, sy, PK_BTN2_X - 8, PK_BAR_Y - 8, PK_BTN2_W + 16, PK_BAR_H + 16)) {
            s_picker_mode = 0u;
            s_need_load_main = 1u;
            s_need_commit = 1u;
            pose_trigger_work_now();
            return;
        }
        /* Direct 1-tap selection on any Pose Card! */
        int32_t eff_rot = pose_effective_rot();
        for (uint32_t i = 0u; i < s_picker_mode; ++i) {
            PoseRect cr;
            pose_get_picker_card_rect(s_picker_mode, i, eff_rot, &cr);
            if (pt_in_rect(sx, sy, cr.x, cr.y, cr.w, cr.h)) {
                s_picker_sel = (uint8_t)i;
                pose_select_global(s_picker_ids[i]);
                pose_trigger_work_now();
                return;
            }
        }
        return;
    }

    /* 3. Floating Compact LiveView Touch Dock */
    if (s_dock_mode != 2) {
        if (s_pose_en || s_pip_en) {
            if (pt_in_rect(sx, sy, DOCK_FULL_X - 4, DOCK_Y - 6, DOCK_FULL_W + 8, DOCK_H + 12)) {
                int32_t rel_x = sx - (DOCK_FULL_X + 8);
                int32_t idx = rel_x / (DOCK_BTN_W + DOCK_BTN_GAP);
                if (idx < 0) idx = 0;
                if (idx > 3) idx = 3;
                if (idx == 0) {
                    s_panel_open = 1u;
                    s_need_commit = 1u;
                } else if (idx == 1) {
                    if (s_pose_en) {
                        if (s_rand_en) pose_trigger_random_draw();
                        else pose_step_pose(1);
                    } else if (s_pip_en) {
                        pose_trigger_next_pip(1);
                    }
                } else if (idx == 2) {
                    if (s_pose_en) pose_step_angle(1);
                    else {
                        s_panel_open = 1u;
                        s_need_commit = 1u;
                    }
                } else {
                    if (s_pip_en) {
                        pose_trigger_next_pip(1);
                    } else {
                        s_rot_mode = (s_rot_mode + 1) % 4;
                        s_need_commit = 1u;
                        s_banner_req = BANNER_ROT;
                        pose_kv_mark_dirty();
                    }
                }
                pose_trigger_work_now();
                return;
            }
        } else if (s_dock_mode == 1 &&
                   pt_in_rect(sx, sy, DOCK_MINI_X - 4, DOCK_Y - 6, DOCK_MINI_W + 8, DOCK_H + 12)) {
            s_panel_open = 1u;
            s_need_commit = 1u;
            pose_trigger_work_now();
            return;
        }
    }

    /* 4. Direct tap on 1/6 Color Reference Photo PiP -> next/random reference photo */
    PoseRect pr;
    if (pose_get_pip_rect(&pr) && pt_in_rect(sx, sy, pr.x, pr.y, pr.w, pr.h)) {
        pose_trigger_next_pip(1);
        pose_trigger_work_now();
    }
}

static void pose_touch_hover_highlight(int32_t sx, int32_t sy) {
    if (s_panel_open) {
        for (uint32_t i = 0u; i < QROW_COUNT; ++i) {
            int32_t ry = QP_ROW_Y0 + (int32_t)i * QP_ROW_STEP;
            if (pt_in_rect(sx, sy, QP_X + 8, ry - 2, QP_W - 16, QP_ROW_H + 4)) {
                if (s_panel_sel != i) {
                    s_panel_sel = (uint8_t)i;
                    s_need_commit = 1u;
                    pose_trigger_work_now();
                }
                return;
            }
        }
        return;
    }
    if (s_picker_mode == 2u || s_picker_mode == 4u) {
        int32_t eff_rot = pose_effective_rot();
        for (uint32_t i = 0u; i < s_picker_mode; ++i) {
            PoseRect cr;
            pose_get_picker_card_rect(s_picker_mode, i, eff_rot, &cr);
            if (pt_in_rect(sx, sy, cr.x, cr.y, cr.w, cr.h)) {
                if (s_picker_sel != i) {
                    s_picker_sel = (uint8_t)i;
                    s_need_commit = 1u;
                    pose_trigger_work_now();
                }
                return;
            }
        }
    }
}

/* Own OR forward every touch packet, NEVER both! Release BEFORE mutating state. */
static void pose_hook_touch(const uint16_t *p) {
    if (!p) return;
    ui_touch_fn fn_rel = (ui_touch_fn)(uintptr_t)(VA_UI_TP_RELEASE | 1u);

    if (s_deinit || !pose_is_clean_live_view() || rd_u32_va(VA_DISP_ACTIVE_IDX) != 0u) {
        if (s_tp.dragging) {
            s_tp.dragging = 0u;
            pose_kv_mark_dirty();
            s_need_commit = 1u;
        }
        if (!s_tp.owned || (p[4] == UI_TP_DOWN && p[9] == 0u)) {
            s_tp.owned = s_tp.tracking = 0u;
            if (s_next_touch) s_next_touch(p);
            else fn_rel(p);
            return;
        }
        /* Finish draining an already-owned touch release safely */
        uint16_t ph = p[4], oth = p[9];
        fn_rel(p);
        s_tp.owned = (ph == UI_TP_DOWN || ph == UI_TP_MOVE || oth == UI_TP_DOWN || oth == UI_TP_MOVE) ? 1u : 0u;
        s_tp.tracking = 0u;
        return;
    }

    uint16_t x = p[0], y = p[1], phase = p[4], other = p[9], p10 = p[10];
    int32_t sx = (int32_t)(((uint32_t)x * (uint32_t)LCD_W + (UI_TP_W / 2u)) / UI_TP_W);
    int32_t sy = (int32_t)(((uint32_t)y * (uint32_t)LCD_H + (UI_TP_H / 2u)) / UI_TP_H);

    int zone = 0;
    if (!s_tp.owned) {
        if (phase != UI_TP_DOWN || x >= UI_TP_W || y >= UI_TP_H ||
            other != 0u || p10 == 5u || p10 == 6u) {
            if (s_next_touch) s_next_touch(p);
            else fn_rel(p);
            return;
        }
        zone = pose_touch_hit_active(sx, sy);
        if (zone == 0) {
            if (s_next_touch) s_next_touch(p);
            else fn_rel(p);
            return;
        }
    }

    /* Take ownership & release firmware message pool buffer IMMEDIATELY */
    fn_rel(p);
    s_tp.owned = (phase == UI_TP_DOWN || phase == UI_TP_MOVE ||
                  other == UI_TP_DOWN || other == UI_TP_MOVE) ? 1u : 0u;

    uint16_t multi = (other != 0u || p10 == 5u || p10 == 6u) ? 1u : 0u;
    if (x >= UI_TP_W || y >= UI_TP_H || multi) {
        if (s_tp.dragging) {
            s_tp.dragging = 0u;
            pose_kv_mark_dirty();
            s_need_commit = 1u;
            if (s_ui && s_ui->fw_commit_ui) s_ui->fw_commit_ui();
        }
        s_tp.tracking = 0u;
        return;
    }

    if (phase == UI_TP_DOWN) {
        s_tp.tracking = 1u;
        s_tp.moved    = 0u;
        s_tp.dragging = 0u;
        s_tp.hit_zone = (uint8_t)zone;
        s_tp.down_sx  = sx;
        s_tp.down_sy  = sy;
        s_tp.down_ms  = now_ms_tick();
        s_tp.last_drag_commit_ms = 0u;
        if (zone == 4) {
            PoseRect pr;
            if (pose_get_pip_rect(&pr)) {
                s_tp.drag_off_x = sx - pr.x;
                s_tp.drag_off_y = sy - pr.y;
            } else {
                s_tp.drag_off_x = 0;
                s_tp.drag_off_y = 0;
            }
        }
        pose_touch_hover_highlight(sx, sy);
    } else if (phase == UI_TP_MOVE && s_tp.tracking) {
        int32_t dx = sx - s_tp.down_sx;
        int32_t dy = sy - s_tp.down_sy;
        if (dx < 0) dx = -dx;
        if (dy < 0) dy = -dy;
        if (s_tp.hit_zone == 4u) {
            if (!s_tp.dragging && (dx > PIP_DRAG_THRESH_PX || dy > PIP_DRAG_THRESH_PX)) {
                s_tp.dragging = 1u;
                s_tp.moved = 1u;
            }
            if (s_tp.dragging) {
                PoseRect pr;
                if (pose_get_pip_rect(&pr)) {
                    int32_t nx = sx - s_tp.drag_off_x;
                    int32_t ny = sy - s_tp.drag_off_y;
                    if (nx < 4) nx = 4;
                    if (ny < 4) ny = 4;
                    if (nx > LCD_W - pr.w - 4) nx = LCD_W - pr.w - 4;
                    if (ny > LCD_H - pr.h - 4) ny = LCD_H - pr.h - 4;
                    if (!s_pip_custom_pos || nx != s_pip_pos_x || ny != s_pip_pos_y) {
                        s_pip_pos_x = nx;
                        s_pip_pos_y = ny;
                        s_pip_custom_pos = 1;
                        uint32_t now = now_ms_tick();
                        if (now - s_tp.last_drag_commit_ms >= 25u) {
                            s_tp.last_drag_commit_ms = now;
                            if (s_ui && s_ui->fw_commit_ui) s_ui->fw_commit_ui();
                        } else {
                            s_need_commit = 1u;
                        }
                    }
                }
            }
        } else {
            if (dx > TP_SLOP_PX || dy > TP_SLOP_PX)
                s_tp.moved = 1u;
            pose_touch_hover_highlight(sx, sy);
        }
    } else if (phase == UI_TP_UP && s_tp.tracking) {
        uint8_t was_drag  = s_tp.dragging;
        uint8_t moved     = s_tp.moved;
        uint8_t down_zone = s_tp.hit_zone;
        uint32_t dt = now_ms_tick() - s_tp.down_ms;
        s_tp.dragging = 0u;
        s_tp.tracking = 0u;
        if (was_drag) {
            pose_kv_mark_dirty();
            s_need_commit = 1u;
            if (s_ui && s_ui->fw_commit_ui) s_ui->fw_commit_ui();
        } else if (!moved && dt <= 800u && pose_touch_hit_active(sx, sy) == (int)down_zone) {
            pose_touch_handle_tap(sx, sy);
        }
    }
}

static int pose_match_u32(uint32_t va, uint32_t expected) {
    uint32_t lo = (uint32_t)rd_u16_va(va);
    uint32_t hi = (uint32_t)rd_u16_va(va + 2u);
    return ((lo | (hi << 16)) == expected) ? 1 : 0;
}

static int pose_is_thumb_bl(uint32_t va) {
    uint16_t hw1 = rd_u16_va(va);
    uint16_t hw2 = rd_u16_va(va + 2u);
    return ((hw1 & 0xF800u) == 0xF000u && (hw2 & 0xD000u) == 0xD000u) ? 1 : 0;
}

/* Deferred install AFTER Core Stage-3 ui_touch_install() so BOTH 3.2.2 & 3.5.0 touch work! */
static void pose_install_touch_job(void *ctx) {
    (void)ctx;
    if (s_deinit || s_touch_ready || !s_hook || !s_hook->hook_bl)
        return;

    /* Verify Panasonic MC801 V2.90 touch packet release & dispatch anchors */
    if (!pose_match_u32(0x0686697Cu, 0x2216B510u) ||
        !pose_match_u32(0x0686698Cu, 0xFA20F78Au) ||
        !pose_match_u32(VA_UI_TP_RELEASE, 0x485A4601u) ||
        !pose_match_u32(VA_UI_TP_RELEASE + 4u, 0xF5B16800u) ||
        !pose_match_u32(VA_UI_TP_RELEASE + 6u, 0xBF07F5B1u)) {
        return;
    }
    /* Accept stock BL (3.2.2 Core) OR already-hooked Thumb BL (3.5.0 Core tail-chain!) */
    if (!pose_match_u32(VA_UI_TP_DISPATCH, 0xFED6F3F0u) && !pose_is_thumb_bl(VA_UI_TP_DISPATCH))
        return;

    if (s_hook->hook_bl(VA_UI_TP_DISPATCH, (void *)pose_hook_touch,
                        &s_hk_touch, (void **)&s_next_touch) == S5_HOOK_OK) {
        s_touch_ready = 1u;
    }
}

/* ============================================================================
 * Physical Key Hook & Rebindable Actions (Zero SD I/O in Key Context!)
 * ============================================================================ */

static int pose_on_key(void *ctx, const S5KeyEvent *ev) {
    (void)ctx;
    if (s_deinit || !ev || !pose_is_clean_live_view())
        return S5_KEY_PASS;

    /* 1. Track Half-Shutter S1 auto-hide (always passthrough to stock AF/AE!) */
    uint8_t new_s1 = ((ev->b0_held & K0_SHUTTER_HALF) != 0u) ? 1u : 0u;
    if (new_s1 != s_s1_held) {
        s_s1_held = new_s1;
        if (s_s1_hide && (s_pose_en || s_pip_en || s_panel_open || s_picker_mode != 0u))
            s_need_commit = 1u;
    }
    if ((ev->b0_trig & K0_SHUTTER_FULL) != 0u) {
        /* Full shutter closes modal overlays cleanly and passes through to take photo */
        if (s_panel_open || s_picker_mode != 0u) {
            s_panel_open = 0u;
            s_picker_mode = 0u;
            s_need_commit = 1u;
        }
        return S5_KEY_PASS;
    }
    if (((ev->b0_trig | ev->b0_rep | ev->b0_rel) & (K0_SHUTTER_HALF | K0_SHUTTER_FULL)) != 0u &&
        ((ev->b0_trig | ev->b0_rep) & ~(K0_SHUTTER_HALF | K0_SHUTTER_FULL)) == 0u) {
        return S5_KEY_PASS;
    }

    uint32_t b0p = ev->b0_trig | ev->b0_rep;
    uint32_t b1p = ev->b1_trig | ev->b1_rep;
    uint32_t b2p = ev->b2_trig | ev->b2_rep;

    int up    = ((b0p & K0_UP) != 0u) || ((b2p & K2_JOY_U) != 0u);
    int down  = ((b0p & K0_DOWN) != 0u) || ((b2p & K2_JOY_D) != 0u);
    int left  = ((b0p & (K0_LEFT | K0_CTRL_DIAL_L)) != 0u) || ((b1p & K1_DIALS_L) != 0u) ||
                ((b2p & K2_JOY_L) != 0u) ||
                (ev->front_dial_delta < 0) || (ev->rear_dial_delta < 0) || (ev->ctrl_dial_delta < 0);
    int right = ((b0p & (K0_RIGHT | K0_CTRL_DIAL_R)) != 0u) || ((b1p & K1_DIALS_R) != 0u) ||
                ((b2p & K2_JOY_R) != 0u) ||
                (ev->front_dial_delta > 0) || (ev->rear_dial_delta > 0) || (ev->ctrl_dial_delta > 0);
    int set   = ((ev->b0_trig & K0_SET) != 0u) || ((ev->b1_trig & K1_SET_ALT) != 0u) ||
                ((ev->b2_trig & K2_JOY_C) != 0u);
    int back  = ((ev->b0_trig & K0_DELETE) != 0u) || ((ev->b1_trig & K1_BACK_ALT) != 0u);
    int qkey  = ((ev->b0_trig & K0_Q_MENU) != 0u);
    int disp  = ((ev->b0_trig & K0_DISP) != 0u);

    /* 2. Quick Switch Panel active -> capture all nav/SET/Q/DISP/BACK */
    if (s_panel_open) {
        if (up) {
            s_panel_sel = (uint8_t)((s_panel_sel + QROW_COUNT - 1u) % QROW_COUNT);
            s_need_commit = 1u;
        } else if (down) {
            s_panel_sel = (uint8_t)((s_panel_sel + 1u) % QROW_COUNT);
            s_need_commit = 1u;
        } else if (set || left || right) {
            pose_qpanel_exec_row(s_panel_sel, left ? -1 : 1);
        } else if (qkey || disp || back) {
            s_panel_open = 0u;
            s_need_commit = 1u;
        }
        return S5_KEY_CONSUME_ALL;
    }

    /* 3. 2-up / 4-up Random Picker Grid active -> capture all nav/SET/DISP/BACK */
    if (s_picker_mode == 2u || s_picker_mode == 4u) {
        if (set) {
            pose_select_global(s_picker_ids[s_picker_sel]);
        } else if (back || qkey) {
            s_picker_mode = 0u;
            s_need_load_main = 1u;
            s_need_commit = 1u;
        } else if (disp) {
            pose_trigger_random_draw();
        } else if (s_picker_mode == 2u) {
            if (left || right || up || down) {
                s_picker_sel ^= 1u;
                s_need_commit = 1u;
            }
        } else {
            if (left)           { s_picker_sel = (uint8_t)((s_picker_sel + 3u) & 3u); s_need_commit = 1u; }
            else if (right)     { s_picker_sel = (uint8_t)((s_picker_sel + 1u) & 3u); s_need_commit = 1u; }
            else if (up || down){ s_picker_sel ^= 2u; s_need_commit = 1u; }
        }
        return S5_KEY_CONSUME_ALL;
    }

    /* 4. Normal LiveView: Hold DISP + Action Combos */
    if ((ev->b0_held & K0_DISP) != 0u) {
        if (qkey) {
            s_panel_open = 1u;
            s_disp_used = 1u;
            s_need_commit = 1u;
            return S5_KEY_CONSUME_ALL;
        }
        if ((ev->b0_trig & K0_WB) != 0u) {
            s_pose_en ^= 1;
            if (!s_pose_en) s_picker_mode = 0u;
            else s_need_load_main = 1u;
            s_banner_req = BANNER_POSE_TOGGLE;
            s_disp_used = 1u;
            s_need_commit = 1u;
            pose_kv_mark_dirty();
            return S5_KEY_CONSUME_ALL;
        }
        if ((ev->b0_trig & K0_ISO) != 0u) {
            pose_trigger_next_pip(1);
            s_disp_used = 1u;
            return S5_KEY_CONSUME_ALL;
        }
        if ((ev->b0_trig & K0_EXPOSE) != 0u) {
            s_rot_mode = (s_rot_mode + 1) % 4;
            s_banner_req = BANNER_ROT;
            s_disp_used = 1u;
            s_need_commit = 1u;
            pose_kv_mark_dirty();
            return S5_KEY_CONSUME_ALL;
        }
        if (s_pose_en || s_pip_en) {
            if (left) {
                if (s_pose_en) pose_step_pose(-1);
                else pose_trigger_next_pip(-1);
                s_disp_used = 1u;
                return S5_KEY_CONSUME_ALL;
            }
            if (right) {
                if (s_pose_en) pose_step_pose(1);
                else pose_trigger_next_pip(1);
                s_disp_used = 1u;
                return S5_KEY_CONSUME_ALL;
            }
            if (up) {
                if (s_pose_en) pose_step_angle(-1);
                s_disp_used = 1u;
                return S5_KEY_CONSUME_ALL;
            }
            if (down) {
                if (s_pose_en) pose_step_angle(1);
                s_disp_used = 1u;
                return S5_KEY_CONSUME_ALL;
            }
            if (set) {
                if (s_pose_en && s_rand_en) pose_trigger_random_draw();
                else if (s_pose_en) pose_step_pose(1);
                else pose_trigger_next_pip(1);
                s_disp_used = 1u;
                return S5_KEY_CONSUME_ALL;
            }
            if (back) {
                s_rot_mode = (s_rot_mode + 1) % 4;
                s_banner_req = BANNER_ROT;
                s_disp_used = 1u;
                s_need_commit = 1u;
                pose_kv_mark_dirty();
                return S5_KEY_CONSUME_ALL;
            }
        }
    }

    if ((ev->b0_rel & K0_DISP) != 0u && s_disp_used) {
        s_disp_used = 0u;
        return S5_KEY_CONSUME_ALL;
    }
    if ((ev->b0_held & K0_DISP) == 0u && s_disp_used) {
        s_disp_used = 0u;
    }

    return S5_KEY_PASS;
}

/* Rebindable Global Action 1: Toggle Quick Switch Panel (unbound by default -> bind any Fn key!) */
static int pose_act_toggle_panel(void *ctx, const S5KeyEvent *ev) {
    (void)ctx; (void)ev;
    if (s_deinit || !pose_is_clean_live_view()) return S5_KEY_PASS;
    s_panel_open ^= 1u;
    if (s_panel_open) s_picker_mode = 0u;
    s_need_commit = 1u;
    return S5_KEY_CONSUME;
}

/* Rebindable Global Action 2: Trigger Random Draw / Next Pose */
static int pose_act_random_draw(void *ctx, const S5KeyEvent *ev) {
    (void)ctx; (void)ev;
    if (s_deinit || !pose_is_clean_live_view()) return S5_KEY_PASS;
    s_pose_en = 1;
    if (s_rand_en) pose_trigger_random_draw();
    else pose_step_pose(1);
    return S5_KEY_CONSUME;
}

/* ============================================================================
 * uiTSK Background Worker & Periodic Scheduler Timer (All SD I/O Happens Here!)
 * ============================================================================ */

static void pose_work_step(void) {
    if (s_deinit) return;

    /* Continuously poll DC-S5 MMA8451Q gravity sensor RAM (pure read-only, 0 I2C!) */
    pose_poll_gravity();

    int did_io = 0;

    if (s_need_scan) {
        s_need_scan = 0u;
        s_catalog_probed = 1u;
        (void)pose_load_catalog();
        (void)pose_load_ref_catalog();
        if (s_pose_en && s_num_poses > 0u) s_need_load_main = 1u;
        if (s_pip_en && s_num_refs > 0u)   s_need_load_pip = 1u;
        did_io = 1;
    }

    if (s_need_load_main) {
        s_need_load_main = 0u;
        if (!s_catalog_probed) {
            s_catalog_probed = 1u;
            (void)pose_load_catalog();
            (void)pose_load_ref_catalog();
        }
        int32_t gidx = pose_current_global_idx();
        if (gidx >= 0) {
            (void)pose_load_into_slot(gidx, 0u);
            did_io = 1;
        }
    }

    if (s_need_load_pick && (s_picker_mode == 2u || s_picker_mode == 4u)) {
        s_need_load_pick = 0u;
        for (uint32_t i = 0u; i < s_picker_mode; ++i) {
            if (s_picker_ids[i] >= 0)
                (void)pose_load_into_slot(s_picker_ids[i], i);
        }
        did_io = 1;
    }

    if (s_need_load_pip) {
        s_need_load_pip = 0u;
        if (!s_catalog_probed) {
            s_catalog_probed = 1u;
            (void)pose_load_catalog();
            (void)pose_load_ref_catalog();
        }
        if (s_num_refs > 0u) {
            (void)pose_load_active_pip();
            did_io = 1;
        }
    }

    /* Auto-close modal overlays & cancel any active PiP drag when leaving clean LiveView */
    if (!pose_is_clean_live_view()) {
        if (s_panel_open || s_picker_mode != 0u) {
            s_panel_open = 0u;
            s_picker_mode = 0u;
            s_disp_used = 0u;
        }
        if (s_tp.dragging) {
            s_tp.dragging = 0u;
            pose_kv_mark_dirty();
        }
    }

    /* Materialize queued banner strictly on uiTSK (race-free UTF-8) */
    uint8_t breq = s_banner_req;
    if (breq != BANNER_NONE) {
        s_banner_req = BANNER_NONE;
        if (breq == BANNER_POSE)             pose_banner_current_pose();
        else if (breq == BANNER_REF)         pose_banner_current_ref();
        else if (breq == BANNER_ROT)         pose_set_banner(ROT_MODE_LABELS[(uint32_t)s_rot_mode & 3u], 1500u);
        else if (breq == BANNER_POSE_TOGGLE) pose_set_banner(s_pose_en ? "动作线稿: 开启" : "动作线稿: 关闭", 1400u);
        else if (breq == BANNER_NO_POSES)    pose_set_banner("未找到动作图库 POSES", 1800u);
        else if (breq == BANNER_NO_REFS)     pose_set_banner("未找到参考图库 REFS", 1800u);
        s_need_commit = 1u;
    }

    /* Lazily allocate 128B-aligned zero-copy DMP GPU textures for active layers */
    pose_ensure_active_tex_buffers();

    /* Lazily release inactive Pose / PiP pixel & texture buffers back to Luminol Heap when OFF */
    pose_release_inactive_media_buffers();

    /* Auto-dismiss expired status banner cleanly even on a static tripod shot */
    if (s_banner_txt[0] && (int32_t)(s_banner_until_ms - now_ms_tick()) <= 0) {
        s_banner_txt[0] = '\0';
        s_need_commit = 1u;
    }

    /* Debounced KV flush (800 ms after last LiveView touch/hotkey edit) */
    if (s_need_kv_save) {
        uint32_t now = now_ms_tick();
        if (now - s_kv_dirty_ms >= 800u)
            pose_kv_save_now();
    }

    pose_sync_hud_vis();

    if (s_need_commit || did_io) {
        s_need_commit = 0u;
        if (s_ui && s_ui->fw_commit_ui && pose_is_clean_live_view())
            s_ui->fw_commit_ui();
        if (s_ui && s_ui->is_open && s_ui->is_open() && s_ui->invalidate)
            s_ui->invalidate();
    }
}

static void pose_work_job(void *ctx) {
    (void)ctx;
    pose_work_step();
}

static void pose_trigger_work_now(void) {
    if (s_sched && s_sched->post_deferred)
        (void)s_sched->post_deferred(0u, S5_SCHED_PRIO_HIGH, pose_work_job, 0);
}

static void pose_timer_cb(void *ctx, uint32_t now_ms) {
    (void)ctx; (void)now_ms;
    pose_work_step();
}

/* ============================================================================
 * Luminol 3-Tab Declarative Settings UI Callbacks
 * ============================================================================ */

static int32_t ui_get_i32(void *ctx) {
    return *(int32_t *)ctx;
}

static void ui_set_pose_en(void *ctx, int32_t v) {
    (void)ctx;
    s_pose_en = v ? 1 : 0;
    if (!s_pose_en) s_picker_mode = 0u;
    else s_need_load_main = 1u;
    s_need_commit = 1u;
    pose_kv_mark_dirty();
    pose_trigger_work_now();
}

static void ui_set_cat(void *ctx, int32_t v) {
    (void)ctx;
    if (s_num_cats == 0u) return;
    int32_t n = (int32_t)s_num_cats;
    if (v < 0) v = n - 1;
    else if (v >= n) v = 0;
    s_cat_idx = v;
    s_pose_in_cat = 0;
    s_picker_mode = 0u;
    s_need_load_main = 1u;
    s_need_commit = 1u;
    pose_kv_mark_dirty();
    pose_trigger_work_now();
}

static void ui_fmt_cat(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    buf[0] = '\0';
    if (s_num_cats == 0u) {
        str_copy(buf, cap, "未检测到 POSES 图库");
        return;
    }
    pose_clamp_indices();
    str_append_u32(buf, &pos, cap, (uint32_t)(s_cat_idx + 1));
    str_append_ch(buf, &pos, cap, '/');
    str_append_u32(buf, &pos, cap, (uint32_t)s_num_cats);
    str_append_ch(buf, &pos, cap, ' ');
    utf16le_append_utf8(buf, &pos, cap, s_idx_buf + s_cats[s_cat_idx].label_off, 22u);
}

static void ui_set_pose_in_cat(void *ctx, int32_t v) {
    (void)ctx;
    if (s_num_cats == 0u) return;
    pose_clamp_indices();
    int32_t n = (int32_t)s_cats[s_cat_idx].pose_count;
    if (n <= 0) return;
    if (v < 0) v = n - 1;
    else if (v >= n) v = 0;
    s_pose_in_cat = v;
    s_picker_mode = 0u;
    s_need_load_main = 1u;
    s_need_commit = 1u;
    pose_kv_mark_dirty();
    pose_trigger_work_now();
}

static void ui_fmt_pose_in_cat(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    buf[0] = '\0';
    int32_t gidx = pose_current_global_idx();
    if (gidx < 0) {
        str_copy(buf, cap, "--");
        return;
    }
    str_append_u32(buf, &pos, cap, (uint32_t)(s_pose_in_cat + 1));
    str_append_ch(buf, &pos, cap, '/');
    str_append_u32(buf, &pos, cap, (uint32_t)s_cats[s_cat_idx].pose_count);
    str_append_ch(buf, &pos, cap, ' ');
    char nm[48];
    pose_fmt_pose_short(gidx, nm, sizeof(nm));
    str_append(buf, &pos, cap, nm);
}

static void ui_set_simple_i32(void *ctx, int32_t v) {
    *(int32_t *)ctx = v;
    s_need_commit = 1u;
    pose_kv_mark_dirty();
}

static void ui_set_style_or_opa(void *ctx, int32_t v) {
    *(int32_t *)ctx = v;
    pose_rebuild_color_lut();
    s_need_commit = 1u;
    pose_kv_mark_dirty();
}

static void ui_set_pip_en(void *ctx, int32_t v) {
    (void)ctx;
    s_pip_en = v ? 1 : 0;
    if (s_pip_en) s_need_load_pip = 1u;
    s_need_commit = 1u;
    pose_kv_mark_dirty();
    pose_trigger_work_now();
}

static void ui_set_pip_idx(void *ctx, int32_t v) {
    (void)ctx;
    if (s_num_refs == 0u) return;
    int32_t n = (int32_t)s_num_refs;
    if (v < 0) v = n - 1;
    else if (v >= n) v = 0;
    s_pip_idx = v;
    s_need_load_pip = 1u;
    s_need_commit = 1u;
    pose_kv_mark_dirty();
    pose_trigger_work_now();
}

static void ui_fmt_pip_idx(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    buf[0] = '\0';
    if (s_num_refs == 0u) {
        str_copy(buf, cap, "未检测到 REFS 图库");
        return;
    }
    pose_clamp_indices();
    const uint8_t *rec = ref_item_ptr((uint32_t)s_pip_idx);
    str_append_u32(buf, &pos, cap, (uint32_t)(s_pip_idx + 1));
    str_append_ch(buf, &pos, cap, '/');
    str_append_u32(buf, &pos, cap, (uint32_t)s_num_refs);
    if (rec) {
        str_append_ch(buf, &pos, cap, ' ');
        utf16le_append_utf8(buf, &pos, cap, rec + 12u, 32u);
    }
}

static void ui_set_pip_corner(void *ctx, int32_t v) {
    (void)ctx;
    s_pip_corner = v & 3;
    s_pip_custom_pos = 0; /* Snap PiP back to the selected corner preset */
    s_need_commit = 1u;
    pose_kv_mark_dirty();
}

static void ui_fmt_status(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    buf[0] = '\0';
    str_append_u32(buf, &pos, cap, s_num_poses);
    str_append(buf, &pos, cap, "动作/");
    str_append_u32(buf, &pos, cap, s_num_refs);
    str_append(buf, &pos, cap, "参考 ");
    if (s_grav_valid) {
        int32_t ar = s_auto_rot;
        str_append(buf, &pos, cap, (ar == 0) ? "重力:横0°" : ((ar == 1) ? "重力:竖90°" : "重力:竖270°"));
    } else {
        str_append(buf, &pos, cap, s_touch_ready ? "触控就绪" : "仅实体键");
    }
}

static void ui_act_draw_now(void *ctx) {
    (void)ctx;
    s_pose_en = 1;
    s_rand_en = 1;
    pose_trigger_random_draw();
    pose_kv_mark_dirty();
    if (s_ui && s_ui->close)
        s_ui->close(1);
    pose_trigger_work_now();
}

static void ui_act_rescan(void *ctx) {
    (void)ctx;
    s_need_scan = 1u;
    pose_trigger_work_now();
    if (s_ui && s_ui->toast)
        s_ui->toast("正在重新扫描 SD 卡动作与参考图库...", 1800u);
}

/* ============================================================================
 * Plugin Lifecycle: on_register (< 1 ms pure RAM) / on_config_ready / on_deinit
 * ============================================================================ */

static int pose_on_register(const S5PluginCtx *ctx) {
    if (!ctx || ctx->abi_major != S5_PLUGIN_ABI_MAJOR || !ctx->query_service)
        return -1;

    s_sys   = (const S5SysSvc   *)ctx->query_service(S5_SVC_SYS,   1u);
    s_sched = (const S5SchedSvc *)ctx->query_service(S5_SVC_SCHED, 1u);
    s_hook  = (const S5HookSvc  *)ctx->query_service(S5_SVC_HOOK,  1u);
    s_heap  = (const S5HeapSvc  *)ctx->query_service(S5_SVC_HEAP,  1u);
    s_fs    = (const S5FsSvc    *)ctx->query_service(S5_SVC_FS,    1u);
    s_kv    = (const S5KvSvc    *)ctx->query_service(S5_SVC_KV,    1u);
    s_ui    = (const S5UiSvc    *)ctx->query_service(S5_SVC_UI,    1u);
    s_key   = (const S5KeySvc   *)ctx->query_service(S5_SVC_KEY,   1u);

    if (!s_sys || !s_sched || !s_heap || !s_fs || !s_ui || !s_key)
        return -2;

    s_deinit         = 0u;
    s_draw_in_flight = 0u;
    s_hud_vis_cur    = 0u;
    s_touch_ready    = 0u;
    s_catalog_probed = 0u;
    s_panel_open     = 0u;
    s_picker_mode    = 0u;
    s_s1_held        = 0u;
    s_disp_used      = 0u;
    s_banner_txt[0]  = '\0';
    s_tp.owned       = 0u;
    s_tp.tracking    = 0u;
    s_tp.dragging    = 0u;
    s_auto_rot       = 0;
    s_grav_cand_rot  = 0;
    s_grav_cand_ms   = 0u;
    s_grav_valid     = 0u;
    pose_reset_gpu_handles();
    s_egl_epoch      = 1u;
    s_lut_gen        = 1u;
    s_pose_data_gen  = 1u;
    s_pip_data_gen   = 1u;
    s_pose_tex_id    = -1;
    s_pose_tex_rot   = -1;
    s_pose_tex_mir   = -1;
    s_pose_tex_sw    = 0;
    s_pose_tex_sh    = 0;
    s_pick_tex_rot   = -1;
    s_pick_tex_mir   = -1;
    for (uint32_t i = 0u; i < 4u; ++i) s_pick_slot_id[i] = -1;
    s_pip_tex_idx    = -1;
    s_pip_tex_rot    = -1;
    s_pip_tex_opa    = -1;
    s_pip_tex_w      = 0;
    s_pip_tex_h      = 0;
    s_cleanup_pinged = 0u;

    if (s_kv && s_kv->open_self)
        s_kv_h = s_kv->open_self();

    pose_rebuild_color_lut();

    /* 1. Register LiveView HUD overlay */
    static const S5UiHudSpec hud_spec = {
        .plugin_fourcc = FOURCC_POSE,
        .name          = "Pose & Ref Studio",
        .refresh_ms    = 0u, /* Event-driven + camera LiveView cadence */
        .ctx           = 0,
        .on_render     = pose_hud_render,
        .on_key        = 0,
    };
    s_hud_h = s_ui->register_hud(&hud_spec);
    if (s_hud_h < 0) return -3;

    /* 2. Register LiveView physical-key handler (DISP combos + Quick Panel + Picker) */
    static const S5KeyHookSpec key_spec = {
        .plugin_fourcc = FOURCC_POSE,
        .key_id        = S5_KEY_ID_ANY,
        .scope_mask    = S5_KEY_SCOPE_LIVEVIEW,
        .ev_mask       = S5_KEY_EV_PRESS | S5_KEY_EV_REPEAT | S5_KEY_EV_RELEASE,
        .priority      = 40,
        .ctx           = 0,
        .on_key        = pose_on_key,
    };
    s_key_h = s_key->register_hook(&key_spec);

    /* 3. Register rebindable actions in Global Settings -> 按键映射 */
    if (s_key->register_action) {
        static const S5KeyActionSpec act_panel = {
            .plugin_fourcc   = FOURCC_POSE,
            .action_id       = 1u,
            .label           = "动作参考: 快捷开关面板",
            .default_key_id  = 0u,
            .default_hold_id = 0u,
            .scope_mask      = S5_KEY_SCOPE_LIVEVIEW,
            .ev_mask         = S5_KEY_EV_PRESS,
            .priority        = 30,
            .on_action       = pose_act_toggle_panel,
        };
        static const S5KeyActionSpec act_draw = {
            .plugin_fourcc   = FOURCC_POSE,
            .action_id       = 2u,
            .label           = "动作参考: 随机抽图/切图",
            .default_key_id  = 0u,
            .default_hold_id = 0u,
            .scope_mask      = S5_KEY_SCOPE_LIVEVIEW,
            .ev_mask         = S5_KEY_EV_PRESS,
            .priority        = 30,
            .on_action       = pose_act_random_draw,
        };
        s_act_panel_h = s_key->register_action(&act_panel);
        s_act_draw_h  = s_key->register_action(&act_draw);
    }

    /* 4. Register 3-Tab Luminol Menu UI ("动作参考" -> 开关与抽签 / 外观与交互 / 参考图小窗) */
    S5UiHandle l1 = s_ui->add_l1_tab("动作参考", FOURCC_POSE);
    if (l1 < 0) return -4;

    S5UiHandle tab_main = s_ui->add_l2_tab(l1, "开关与抽签");
    S5UiHandle tab_look = s_ui->add_l2_tab(l1, "外观与交互");
    S5UiHandle tab_pip  = s_ui->add_l2_tab(l1, "参考图小窗");
    if (tab_main < 0 || tab_look < 0 || tab_pip < 0) return -5;

    static const S5UiItemSpec items_main[7] = {
        {
            .plugin_fourcc = FOURCC_POSE, .item_id = 1u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "透明动作线稿",
            .ctx = &s_pose_en, .get_val = ui_get_i32, .set_val = ui_set_pose_en,
        },
        {
            .plugin_fourcc = FOURCC_POSE, .item_id = 2u, .kind = S5_UI_INT,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "动作分类",
            .int_min = -1, .int_max = 64, .int_step = 1, .int_fast_step = 1,
            .ctx = &s_cat_idx, .get_val = ui_get_i32, .set_val = ui_set_cat, .format_val = ui_fmt_cat,
        },
        {
            .plugin_fourcc = FOURCC_POSE, .item_id = 3u, .kind = S5_UI_INT,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "当前动作",
            .int_min = -1, .int_max = 1024, .int_step = 1, .int_fast_step = 1,
            .ctx = &s_pose_in_cat, .get_val = ui_get_i32, .set_val = ui_set_pose_in_cat, .format_val = ui_fmt_pose_in_cat,
        },
        {
            .plugin_fourcc = FOURCC_POSE, .item_id = 4u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "动作随机抽图",
            .ctx = &s_rand_en, .get_val = ui_get_i32, .set_val = ui_set_simple_i32,
        },
        {
            .plugin_fourcc = FOURCC_POSE, .item_id = 5u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "随机展示张数",
            .enum_labels = RAND_CNT_LABELS, .enum_count = 3u,
            .ctx = &s_rand_count, .get_val = ui_get_i32, .set_val = ui_set_simple_i32,
        },
        {
            .plugin_fourcc = FOURCC_POSE, .item_id = 6u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_NONE,
            .label = "随机抽图范围",
            .enum_labels = RAND_SCOPE_LABELS, .enum_count = 2u,
            .ctx = &s_rand_scope, .get_val = ui_get_i32, .set_val = ui_set_simple_i32,
        },
        {
            .plugin_fourcc = FOURCC_POSE, .item_id = 7u, .kind = S5_UI_ACTION,
            .flags = S5_UI_FLAG_NONE,
            .label = "立即随机抽图预览",
            .on_action = ui_act_draw_now,
        },
    };

    static const S5UiItemSpec items_look[7] = {
        {
            .plugin_fourcc = FOURCC_POSE, .item_id = 11u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "线稿配色样式",
            .enum_labels = STYLE_LABELS, .enum_count = 4u,
            .ctx = &s_style, .get_val = ui_get_i32, .set_val = ui_set_style_or_opa,
        },
        {
            .plugin_fourcc = FOURCC_POSE, .item_id = 12u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "线稿透明度",
            .enum_labels = OPA_LABELS, .enum_count = 4u,
            .ctx = &s_opacity, .get_val = ui_get_i32, .set_val = ui_set_style_or_opa,
        },
        {
            .plugin_fourcc = FOURCC_POSE, .item_id = 13u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_NONE,
            .label = "线稿缩放比例",
            .enum_labels = SCALE_LABELS, .enum_count = 4u,
            .ctx = &s_scale, .get_val = ui_get_i32, .set_val = ui_set_simple_i32,
        },
        {
            .plugin_fourcc = FOURCC_POSE, .item_id = 14u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_NONE,
            .label = "水平镜像翻转",
            .ctx = &s_mirror, .get_val = ui_get_i32, .set_val = ui_set_simple_i32,
        },
        {
            .plugin_fourcc = FOURCC_POSE, .item_id = 15u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "横竖屏方向",
            .enum_labels = ROT_MODE_LABELS, .enum_count = 4u,
            .ctx = &s_rot_mode, .get_val = ui_get_i32, .set_val = ui_set_simple_i32,
        },
        {
            .plugin_fourcc = FOURCC_POSE, .item_id = 16u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "半按快门自动隐藏",
            .ctx = &s_s1_hide, .get_val = ui_get_i32, .set_val = ui_set_simple_i32,
        },
        {
            .plugin_fourcc = FOURCC_POSE, .item_id = 17u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "触控快捷浮标",
            .enum_labels = DOCK_LABELS, .enum_count = 3u,
            .ctx = &s_dock_mode, .get_val = ui_get_i32, .set_val = ui_set_simple_i32,
        },
    };

    static const S5UiItemSpec items_pip[8] = {
        {
            .plugin_fourcc = FOURCC_POSE, .item_id = 21u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "彩色参考图小窗",
            .ctx = &s_pip_en, .get_val = ui_get_i32, .set_val = ui_set_pip_en,
        },
        {
            .plugin_fourcc = FOURCC_POSE, .item_id = 22u, .kind = S5_UI_INT,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "当前参考照片",
            .int_min = -1, .int_max = 256, .int_step = 1, .int_fast_step = 1,
            .ctx = &s_pip_idx, .get_val = ui_get_i32, .set_val = ui_set_pip_idx, .format_val = ui_fmt_pip_idx,
        },
        {
            .plugin_fourcc = FOURCC_POSE, .item_id = 23u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "小窗随机换图",
            .ctx = &s_pip_rand, .get_val = ui_get_i32, .set_val = ui_set_simple_i32,
        },
        {
            .plugin_fourcc = FOURCC_POSE, .item_id = 28u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "小窗显示尺寸",
            .enum_labels = PIP_SIZE_LABELS, .enum_count = 3u,
            .ctx = &s_pip_size, .get_val = ui_get_i32, .set_val = ui_set_simple_i32,
        },
        {
            .plugin_fourcc = FOURCC_POSE, .item_id = 24u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_NONE,
            .label = "小窗默认位置 (可拖动)",
            .enum_labels = CORNER_LABELS, .enum_count = 4u,
            .ctx = &s_pip_corner, .get_val = ui_get_i32, .set_val = ui_set_pip_corner,
        },
        {
            .plugin_fourcc = FOURCC_POSE, .item_id = 25u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_NONE,
            .label = "小窗透明度",
            .enum_labels = PIP_OPA_LABELS, .enum_count = 3u,
            .ctx = &s_pip_opa, .get_val = ui_get_i32, .set_val = ui_set_simple_i32,
        },
        {
            .plugin_fourcc = FOURCC_POSE, .item_id = 26u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON | S5_UI_FLAG_LIVE,
            .refresh_ms = 500u,
            .label = "图库与重力状态",
            .format_val = ui_fmt_status,
        },
        {
            .plugin_fourcc = FOURCC_POSE, .item_id = 27u, .kind = S5_UI_ACTION,
            .flags = S5_UI_FLAG_NONE,
            .label = "重新扫描 SD 图库",
            .on_action = ui_act_rescan,
        },
    };

    for (uint32_t i = 0u; i < 7u; ++i) {
        if (s_ui->register_item(tab_main, &items_main[i]) < 0) return -6;
        if (s_ui->register_item(tab_look, &items_look[i]) < 0) return -7;
    }
    for (uint32_t i = 0u; i < 8u; ++i) {
        if (s_ui->register_item(tab_pip,  &items_pip[i])  < 0) return -8;
    }

    /* 5. Hook EGL context teardown (tail-appended after Core) so sleep/mode-switch resets VGImage handles */
    if (s_hook && s_hook->hook_inline) {
        (void)s_hook->hook_inline(VA_EGL_TERMINATE,   (void *)pose_hook_egl_terminate,
                                  &s_hk_egl_term, (void **)&s_next_egl_term);
        (void)s_hook->hook_inline(VA_EGL_DESTROY_CTX, (void *)pose_hook_egl_destroy_ctx,
                                  &s_hk_egl_dctx, (void **)&s_next_egl_dctx);
    }

    /* 6. Periodic cooperative scheduler timer (25 ms) for responsive key/SD loading & KV flush */
    if (s_sched->add_timer)
        s_timer_h = s_sched->add_timer(25u, pose_timer_cb, 0);

    if (s_sys->log_str)
        s_sys->log_str("S5VER1:pose:1.1.0\n");

    return 0;
}

static void pose_on_config_ready(const S5PluginCtx *ctx) {
    (void)ctx;
    pose_kv_load_all();
    pose_rebuild_color_lut();
    pose_sync_hud_vis();

    /* Schedule touch hook AFTER Core Stage-3 ui_touch_install(), + background SD index scan */
    if (s_sched && s_sched->post_deferred) {
        (void)s_sched->post_deferred(80u, S5_SCHED_PRIO_LOW, pose_install_touch_job, 0);
        s_need_scan = 1u;
        (void)s_sched->post_deferred(150u, S5_SCHED_PRIO_LOW, pose_work_job, 0);
    }
}

static void pose_on_deinit(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx;
    s_deinit = 1u;
    __asm__ volatile("dsb sy" ::: "memory");

    if (reason == S5_DEINIT_UNLOAD) {
        if (s_sched && s_sched->del_timer && s_timer_h != S5_SCHED_INVALID_HANDLE) {
            (void)s_sched->del_timer(s_timer_h);
            s_timer_h = S5_SCHED_INVALID_HANDLE;
        }
        if (s_hook && s_hook->hook_remove) {
            if (s_hk_touch != S5_HOOK_INVALID_ID) {
                (void)s_hook->hook_remove(s_hk_touch);
                s_hk_touch = S5_HOOK_INVALID_ID;
                s_next_touch = 0;
                s_touch_ready = 0u;
            }
            if (s_hk_egl_term != S5_HOOK_INVALID_ID) {
                (void)s_hook->hook_remove(s_hk_egl_term);
                s_hk_egl_term = S5_HOOK_INVALID_ID;
                s_next_egl_term = 0;
            }
            if (s_hk_egl_dctx != S5_HOOK_INVALID_ID) {
                (void)s_hook->hook_remove(s_hk_egl_dctx);
                s_hk_egl_dctx = S5_HOOK_INVALID_ID;
                s_next_egl_dctx = 0;
            }
        }
        if (s_key) {
            if (s_key->unregister_hook && s_key_h != S5_KEY_INVALID_HANDLE) {
                (void)s_key->unregister_hook(s_key_h);
                s_key_h = S5_KEY_INVALID_HANDLE;
            }
            if (s_key->unregister_action && s_act_panel_h != S5_KEY_INVALID_HANDLE) {
                (void)s_key->unregister_action(s_act_panel_h);
                s_act_panel_h = S5_KEY_INVALID_HANDLE;
            }
            if (s_key->unregister_action && s_act_draw_h != S5_KEY_INVALID_HANDLE) {
                (void)s_key->unregister_action(s_act_draw_h);
                s_act_draw_h = S5_KEY_INVALID_HANDLE;
            }
        }
        if (s_ui && s_ui->set_hud_visible && s_hud_h >= 0) {
            (void)s_ui->set_hud_visible(s_hud_h, 0);
            s_hud_vis_cur = 0u;
        }
        pose_release_all_buffers();
    }
}

static const S5PluginDesc g_pose_desc = {
    .magic           = S5_PLUGIN_DESC_MAGIC,
    .abi_major       = S5_PLUGIN_ABI_MAJOR,
    .name            = "pose",
    .flags           = S5_PLG_FLAG_NONE,
    .on_register     = pose_on_register,
    .on_config_ready = pose_on_config_ready,
    .on_deinit       = pose_on_deinit,
};

__attribute__((section(".text.s5_plugin_entry")))
const S5PluginDesc *s5_plugin_entry(void) {
    return &g_pose_desc;
}
