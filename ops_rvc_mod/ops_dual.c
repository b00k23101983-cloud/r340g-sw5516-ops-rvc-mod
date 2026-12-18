#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <unistd.h>

/*
 * Лёгкий тест одновременного вывода двух штатных экранов на R340G (SW 5516)
 * с живой трассировкой тач-событий и стека PageMgr:
 *   - vcar_rvc (0xdf) остаётся в слоте 0x19
 *   - vcar_ops (0x1a) переносится в слот 0x1a поверх vcar_rvc
 *   - у vcar_ops при совместном выводе убирается виджет [0] (0x00100003 800x480 bg)
 *   - IsTopPage (0x0002bbf8) разрешает касания для vcar_rvc (0xdf), пока сверху 0x1a
 *   - PageMgr::OnTouch (0x0002b6b0) трассирует (ev_type, x, y) и состояние слотов
 *   - Лог сбрасывается на USB-флешку (если на ней есть ops_log.txt) и в /pss1/ops_live.log (до 4 КБ)
 */

#define ADDR_CREATE_SHOW_PAGE 0x0002c34cU
#define ADDR_HIDE_PAGE        0x0002b428U
#define ADDR_PAGE_ON_TOUCH    0x0002b6b0U
#define ADDR_IS_TOP_PAGE      0x0002bbf8U
#define ADDR_TOUCH_PASS_CHK   0x000522ecU
#define ADDR_IMG_RENDER       0x0031eda8U
#define ADDR_TEXT_RENDER      0x0031f11cU
#define ADDR_NODE_RENDER      0x0031ffc4U
#define ADDR_PUSH_TOUCH       0x00324814U
#define ADDR_GL_MVP_BUILD     0x00324fe0U
#define ADDR_CALC_BBOX        0x00328ea0U
#define ADDR_MAP_SLOT_1A      0x00451e1eU  /* 0x00451dd0 + 0x1a * 3 */
#define ADDR_PAGE_TBL_1A      0x00452eacU  /* 0x00452d0c + 0x1a * 16 */
#define ADDR_WIDGET_ARR_1A    0x00795ae0U  /* 12 виджетов, [0] = 0x00100003 (12 байт) */
#define ADDR_HDR_CHILDREN_1A  0x00816b40U  /* 3 дочерних узла заголовка [5] (36 байт) */
#define ADDR_FRAME_DIRTY_FLAG 0x00971ea4U  /* флаг перерисовки кадра в цикле 0x00060f4c */
#define ADDR_IGDT_DIRTY_FLAG  0x00a0da58U
#define ADDR_DIRTY_PAGE_BM    0x00a0efe0U
#define ADDR_DIRTY_NODE1_BM   0x00a0f218U
#define ADDR_DIRTY_SLOT_BM    0x00a0f79cU
#define OPS_CAR_NODE_IDX      0x03e4U

#define ADDR_IGDT_STATE_PTR   0x00a0da34U  /* указатель на runtime-таблицу iGDT (обычно 0x00a0f7a0) */
#define ADDR_IGDT_DYN_BASE    0x00a0f7a0U  /* база runtime-таблицы в 0x00321748 (тач-хиттест) */
#define IGDT_DYN_OFFSET_IDX   0x3a37U      /* entry = base + (idx + 0x3a37) * 16, dy по смещению +10 */
#define IGDT_SWITCH_POS_OFF   0x0023b914U  /* base + 0x0023b914 + idx * 4 -> int16_t dx, dy для 0x43xxxxxx */
#define SWITCH_IDX_OPS_FRONT  0x017fU      /* 0x4300017f (bg_vlm) */
#define SWITCH_IDX_OPS_REAR   0x017eU      /* 0x4300017e (bg_hlm) */
#define SWITCH_IDX_OPS_4K     0x016cU      /* 0x4300016c (4k_bg_hla) */
#define RVC_PANEL_DY          77

#define NODE_ID_OPS_CAR       0x010003e4U  /* корневой контейнер машинки + секторов OPS */
#define NODE_ID_OPS_4K_ROOT   0x001002f4U  /* контейнер 4k OPS (только задний бампер) */
#define NODE_ID_OPS_RVC_BTN   0x40100aedU
#define NODE_ID_OPS_BRK_BTN   0x40100aefU
#define NODE_ID_OPS_MUTE_BTN  0x40100af1U
#define NODE_ID_OPS_BAR       0x001002f3U
#define SUB_OPS_BAR_1A        0x00816b88U
#define NODE_ID_OPS_HDR_TXT   0x05100017U
#define NODE_ID_OPS_HDR_LINE  0x40100afbU
#define NODE_ID_RVC_TOP_BG    0x40102591U
#define NODE_ID_RVC_CLOSE_BTN 0x40102592U

#define NODE_ID_RVC_PANEL        0x4010259dU  /* общий контейнер панели настроек RVC (кнопка Назад + белый фон + 3 кнопки + слайдер) */
#define NODE_IDX_RVC_PANEL       0x259dU
#define NODE_IDX_RVC_SLIDER      0x25adU

#define TOUCH_ID_RVC_BACK        0x4010259fU
#define TOUCH_ID_RVC_BRIGHT      0x401025a5U
#define TOUCH_ID_RVC_CONTRAST    0x401025a8U
#define TOUCH_ID_RVC_COLOUR      0x401025abU

/* Поворот +90° (нос вверх, корма вниз), сдвиг влево и масштаб по референсу MIB2 PQ */
#define OPS_CAR_CX_ORIG       430.0f
#define OPS_CAR_CY_ORIG       243.0f
#define OPS_CAR_SCALE         0.63f
#define OPS_CAR_CX_NEW        118.0f
#define OPS_CAR_CY_NEW        228.0f

/* Для 4k OPS (только зад): масштабирование без поворота набок */
#define OPS_4K_CX_ORIG        400.0f
#define OPS_4K_CY_ORIG        222.0f
#define OPS_4K_SCALE          0.48f
#define OPS_4K_CX_NEW         119.5f
#define OPS_4K_CY_NEW         240.0f

#define OPS_MODE_4K           0
#define OPS_MODE_8K           1
#define OPS_MODE_360          2

#define ARROW_BOX_X0          12
#define ARROW_BOX_Y0          12
#define ARROW_BOX_X1          60
#define ARROW_BOX_Y1          60
#define ARROW_HIT_MAX         84
#define ARROW_RELEASE_MAX     120

#define PAGE_RVC 0xdfU
#define PAGE_OPS 0x1aU
#define SLOT_OPS 0x1aU

typedef int EGLBoolean;
typedef void *EGLDisplay;
typedef void *EGLSurface;
typedef int32_t EGLint;

static pthread_mutex_t g_init_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int g_is_hmi = -1;
static volatile int g_hooks_done = 0;
static volatile int g_boot_confirmed = 0;
static volatile int g_dual_active = 0;
static volatile int g_suppress_ops_hide = 0;
static uint64_t g_dual_open_ms = 0;
static uint32_t g_hook_log_cnt = 0;
static uint32_t g_touch_log_cnt = 0;
static uint32_t g_top_log_cnt = 0;
static uint32_t g_pt_log_cnt = 0;
static uint32_t g_car_log_cnt = 0;
static uint32_t g_arrow_log_cnt = 0;
static int g_ops_car_draw_depth = 0;
static int g_ops_4k_depth = 0;
static volatile int g_ops_mode = OPS_MODE_8K;
static volatile int g_ops_car_collapsed = 0;
static volatile int g_car_force_redraw = 0;
static volatile int g_arrow_pressed = 0;
static volatile int g_log_dirty = 0;
static uint32_t g_usb_flushed = 0;
static uint32_t g_pss_flushed = 0;
static int g_pss_rotated = 0;
static uint64_t g_last_flush_ms = 0;
static uint32_t g_ops_tree_nobg[12U * 3U];

static void * volatile real_qt_app_ctor = NULL;
static void * volatile real_eglInitialize = NULL;
static void * volatile real_eglSwapBuffers = NULL;

static uint64_t now_ms(void) {
    struct timeval tv;
    if (gettimeofday(&tv, NULL) != 0) return 0;
    return (uint64_t)tv.tv_sec * 1000ULL + (uint64_t)(tv.tv_usec / 1000U);
}

static void log_msg(const char *fmt, ...) {
    char buf[384];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf) - 1, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if (n >= (int)(sizeof(buf) - 1)) n = (int)(sizeof(buf) - 2);
    buf[n++] = '\n';

    pthread_mutex_lock(&g_log_lock);
    int fd = open("/tmp/ops_dual.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd >= 0) {
        (void)write(fd, buf, (size_t)n);
        close(fd);
    }
    pthread_mutex_unlock(&g_log_lock);
}

static void unescape_mount_path(char *s) {
    char *dst = s;
    while (*s) {
        if (s[0] == '\\' && s[1] >= '0' && s[1] <= '7' &&
            s[2] >= '0' && s[2] <= '7' && s[3] >= '0' && s[3] <= '7') {
            *dst++ = (char)(((s[1] - '0') << 6) | ((s[2] - '0') << 3) | (s[3] - '0'));
            s += 4;
        } else {
            *dst++ = *s++;
        }
    }
    *dst = '\0';
}

static void flush_logs_maybe(int force) {
    uint64_t t = now_ms();
    if (!force && (t - g_last_flush_ms) < 1000ULL) return;
    g_last_flush_ms = t;

    char tmp_buf[4096];
    pthread_mutex_lock(&g_log_lock);
    int fd_src = open("/tmp/ops_dual.log", O_RDONLY);
    if (fd_src < 0) {
        pthread_mutex_unlock(&g_log_lock);
        return;
    }

    /* 1. Пишем новые строки в /pss1/ops_live.log (максимум 4096 байт за весь сеанс), сохраняя предыдущий в ops_prev.log */
    if (g_pss_flushed < 4096U) {
        if (g_pss_flushed == 0U && !g_pss_rotated) {
            g_pss_rotated = 1;
            (void)rename("/pss1/ops_live.log", "/pss1/ops_prev.log");
        }
        if (lseek(fd_src, (off_t)g_pss_flushed, SEEK_SET) >= 0) {
            ssize_t r = read(fd_src, tmp_buf, (size_t)(4096U - g_pss_flushed));
            if (r > 0) {
                int pflags = (g_pss_flushed == 0)
                                 ? (O_WRONLY | O_CREAT | O_TRUNC)
                                 : (O_WRONLY | O_CREAT | O_APPEND);
                int fd_pss = open("/pss1/ops_live.log", pflags, 0644);
                if (fd_pss >= 0) {
                    ssize_t w = write(fd_pss, tmp_buf, (size_t)r);
                    if (w > 0) g_pss_flushed += (uint32_t)w;
                    fsync(fd_pss);
                    close(fd_pss);
                }
            }
        }
    }

    /* 2. Ищем подключённую USB-флешку с файлом-маркером ops_log.txt и сбрасываем туда полный лог */
    FILE *mf = fopen("/proc/mounts", "r");
    if (mf) {
        char line[512];
        while (fgets(line, sizeof(line), mf)) {
            char dev[128], mnt[256], fstype[64];
            if (sscanf(line, "%127s %255s %63s", dev, mnt, fstype) == 3) {
                if (strcmp(fstype, "vfat") == 0 || strcmp(fstype, "fuseblk") == 0 || strcmp(fstype, "exfat") == 0) {
                    unescape_mount_path(mnt);
                    char marker[320];
                    snprintf(marker, sizeof(marker), "%s/ops_log.txt", mnt);
                    if (access(marker, F_OK) == 0) {
                        char outp[320];
                        snprintf(outp, sizeof(outp), "%s/ops_live.log", mnt);
                        if (lseek(fd_src, (off_t)g_usb_flushed, SEEK_SET) >= 0) {
                            int uflags = (g_usb_flushed == 0)
                                             ? (O_WRONLY | O_CREAT | O_TRUNC)
                                             : (O_WRONLY | O_CREAT | O_APPEND);
                            int fd_usb = open(outp, uflags, 0666);
                            if (fd_usb >= 0) {
                                ssize_t r;
                                while ((r = read(fd_src, tmp_buf, sizeof(tmp_buf))) > 0) {
                                    ssize_t w = write(fd_usb, tmp_buf, (size_t)r);
                                    if (w > 0) g_usb_flushed += (uint32_t)w;
                                    else break;
                                }
                                fsync(fd_usb);
                                close(fd_usb);
                            }
                        }
                        break;
                    }
                }
            }
        }
        fclose(mf);
    }

    close(fd_src);
    pthread_mutex_unlock(&g_log_lock);
}

static void *resolve_next_sym(void * volatile *slot, const char *name) {
    void *fn = *slot;
    if (!fn) {
        fn = dlsym(RTLD_NEXT, name);
        if (fn) {
            *slot = fn;
        }
    }
    return fn;
}

static int check_is_hmi(void) {
    int cur = g_is_hmi;
    if (cur >= 0) return cur;

    pthread_mutex_lock(&g_init_lock);
    if (g_is_hmi < 0) {
        char exe[256];
        ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
        int res = 0;
        if (n > 0) {
            exe[n] = '\0';
            const char *slash = strrchr(exe, '/');
            const char *base = slash ? (slash + 1) : exe;
            res = (strcmp(base, "hmi") == 0 || strcmp(base, "hmi.orig") == 0) ? 1 : 0;
        }
        g_is_hmi = res;
        if (res) {
            log_msg("ops_dual: attached to %s (pid=%d uid=%d)", exe, (int)getpid(), (int)getuid());
        }
    }
    cur = g_is_hmi;
    pthread_mutex_unlock(&g_init_lock);
    return cur;
}

static int make_rwx(uintptr_t addr, size_t len) {
    uintptr_t psize = 4096U;
    uintptr_t start = addr & ~(psize - 1U);
    uintptr_t end = (addr + len + psize - 1U) & ~(psize - 1U);
    return mprotect((void *)start, end - start, PROT_READ | PROT_WRITE | PROT_EXEC);
}

static void set_ops_bg(int enable_bg) {
    volatile uint8_t *wcnt = (volatile uint8_t *)(ADDR_PAGE_TBL_1A + 2U);
    volatile uint32_t *warr = (volatile uint32_t *)(ADDR_PAGE_TBL_1A + 12U);
    *wcnt = 12U;
    *warr = enable_bg ? ADDR_WIDGET_ARR_1A : (uint32_t)(uintptr_t)g_ops_tree_nobg;
}

__attribute__((naked)) static void orig_create_show_page(void *pm __attribute__((unused)),
                                                         uint32_t page_id __attribute__((unused))) {
    __asm__ volatile(
        "push {r4, r5, r6, r7, r8, lr}\n"
        "ldr  r5, =0x003ec240\n"
        "ldr  pc, =0x0002c354\n"
    );
}

__attribute__((naked)) static void orig_hide_page(void *pm __attribute__((unused)),
                                                  uint32_t page_id __attribute__((unused))) {
    __asm__ volatile(
        "push {r4, lr}\n"
        "mov  r3, r0\n"
        "ldr  pc, =0x0002b430\n"
    );
}

__attribute__((naked)) static void orig_page_on_touch(void *pm __attribute__((unused)),
                                                      uint32_t ev_type __attribute__((unused)),
                                                      uint32_t *ev __attribute__((unused))) {
    __asm__ volatile(
        "push {r3, r4, r5, r6, r7, lr}\n"
        "ldrb r4, [r0, #0xf0]\n"
        "ldr  pc, =0x0002b6b8\n"
    );
}

__attribute__((naked)) static int orig_is_top_page(void *pm __attribute__((unused)),
                                                   uint32_t page_id __attribute__((unused))) {
    __asm__ volatile(
        "push {r4, r5, r6, r7, r8, lr}\n"
        "mov  r6, r0\n"
        "ldr  pc, =0x0002bc00\n"
    );
}

__attribute__((naked)) static int orig_touch_passthrough(uint32_t page_id __attribute__((unused))) {
    __asm__ volatile(
        "push {r4, lr}\n"
        "mov  r4, r0\n"
        "ldr  pc, =0x000522f4\n"
    );
}

__attribute__((naked)) static void orig_img_render(void *node __attribute__((unused)),
                                                   void *a1 __attribute__((unused)),
                                                   uint32_t a2 __attribute__((unused))) {
    __asm__ volatile(
        "push {r4, r5, r6, r7, r8, sb, sl, fp, lr}\n"
        "sub  sp, sp, #0x74\n"
        "ldr  pc, =0x0031edb0\n"
    );
}

__attribute__((naked)) static void orig_text_render(void *node __attribute__((unused)),
                                                    void *a1 __attribute__((unused)),
                                                    uint32_t a2 __attribute__((unused)),
                                                    uint32_t a3 __attribute__((unused))) {
    __asm__ volatile(
        "push {r4, r5, r6, r7, r8, sb, sl, fp, lr}\n"
        "sub  sp, sp, #0x84\n"
        "ldr  pc, =0x0031f124\n"
    );
}

__attribute__((naked)) static void orig_node_render(void *node __attribute__((unused)),
                                                    uint32_t flag __attribute__((unused))) {
    __asm__ volatile(
        "push {r4, r5, r6, r7, r8, sb, sl, fp, lr}\n"
        "sub  sp, sp, #0x94\n"
        "ldr  pc, =0x0031ffcc\n"
    );
}

__attribute__((naked)) static void orig_gl_mvp_build(const void *ctx __attribute__((unused))) {
    __asm__ volatile(
        "push {r4, r5, r6, r7, r8, sb, sl, fp, lr}\n"
        "ldr  r4, =0x0096d10c\n"
        "ldr  pc, =0x00324fe8\n"
    );
}

__attribute__((naked)) static int orig_calc_bbox(uint32_t mode __attribute__((unused)),
                                                 const void *ctx __attribute__((unused)),
                                                 float *rect __attribute__((unused))) {
    __asm__ volatile(
        "push {r4, r5, r6, r7, r8, sb, sl, fp, lr}\n"
        "mov  r6, r0\n"
        "ldr  pc, =0x00328ea8\n"
    );
}

__attribute__((naked)) static void orig_push_touch(const void *ev __attribute__((unused))) {
    __asm__ volatile(
        "push {r4, r5, r6, lr}\n"
        "ldr  r4, =0x00df0ad0\n"
        "ldr  pc, =0x0032481c\n"
    );
}

static void dump_pm_stack(const char *tag, void *pm) {
    if (!pm) return;
    const volatile uint8_t *b = (const volatile uint8_t *)pm;
    uint8_t top = b[0xf0];
    char line[256];
    int pos = snprintf(line, sizeof(line), "%s pm=%p top=0x%02x:", tag, pm, (unsigned)top);
    for (int idx = (int)top; idx >= 0 && idx >= (int)top - 4; idx--) {
        int slot = idx + 1;
        uint8_t pid = b[(size_t)slot * 8U + 4U];
        uint8_t vis = b[(size_t)slot * 8U + 5U];
        uint32_t obj = *(const volatile uint32_t *)(b + (size_t)slot * 8U);
        uint32_t b5c = (obj > 0x00010000U && obj < 0x40000000U)
                           ? *(const volatile uint8_t *)(uintptr_t)(obj + 0x5cU)
                           : 0xffU;
        if (pos > 0 && pos < (int)sizeof(line) - 48) {
            pos += snprintf(line + pos, sizeof(line) - (size_t)pos,
                            " [%d:p=0x%02x v=%u b5c=%u]", idx, pid, vis, b5c);
        }
    }
    log_msg("%s", line);
}

static void enable_rvc_touch_flag(void *pm) {
    if (!pm) return;
    volatile uint8_t *b = (volatile uint8_t *)pm;
    uint8_t top = b[0xf0];
    if (top > 0x1cU) return;
    for (int idx = (int)top; idx >= 0; idx--) {
        int slot = idx + 1;
        uint8_t pid = b[(size_t)slot * 8U + 4U];
        uint8_t vis = b[(size_t)slot * 8U + 5U];
        uint32_t obj = *(const volatile uint32_t *)(b + (size_t)slot * 8U);
        if (pid == PAGE_RVC && vis && obj >= 0x00010000U && obj < 0x40000000U) {
            *(volatile uint8_t *)(uintptr_t)(obj + 0x5cU) = 1U;
            break;
        }
    }
}

static void set_dyn_node_dy(uint32_t idx, int16_t dy) {
    uintptr_t base_ptr = *(const volatile uint32_t *)(uintptr_t)ADDR_IGDT_STATE_PTR;
    if (base_ptr >= 0x00960000U && base_ptr < 0x01000000U) {
        *(volatile int16_t *)(base_ptr + (uintptr_t)(idx + IGDT_DYN_OFFSET_IDX) * 16U + 10U) = dy;
    }
    if (base_ptr != ADDR_IGDT_DYN_BASE) {
        *(volatile int16_t *)((uintptr_t)ADDR_IGDT_DYN_BASE + (uintptr_t)(idx + IGDT_DYN_OFFSET_IDX) * 16U + 10U) = dy;
    }
}

static void read_switch_dxy(uint32_t idx, int16_t *dx, int16_t *dy) {
    uintptr_t base = *(const volatile uint32_t *)(uintptr_t)ADDR_IGDT_STATE_PTR;
    if (base < 0x00960000U || base >= 0x01000000U) {
        base = ADDR_IGDT_DYN_BASE;
    }
    uintptr_t p = base + (uintptr_t)IGDT_SWITCH_POS_OFF + (uintptr_t)idx * 4U;
    int16_t x = *(const volatile int16_t *)(p + 0U);
    int16_t y = *(const volatile int16_t *)(p + 2U);
    if (x < -80 || x > 80) x = 0;
    if (y < -80 || y > 80) y = 0;
    *dx = x;
    *dy = y;
}

static void set_rvc_panel_shift(int16_t dy) {
    set_dyn_node_dy(NODE_IDX_RVC_PANEL, dy);
    set_dyn_node_dy(NODE_IDX_RVC_SLIDER, (int16_t)(-dy));
}

#define PATH_COLLAPSED_STATE "/pss1/ops_collapsed"

static volatile int g_collapsed_save_dirty = 0;

static void load_collapsed_state(void) {
    int fd = open(PATH_COLLAPSED_STATE, O_RDONLY);
    if (fd >= 0) {
        char ch = '0';
        ssize_t r = read(fd, &ch, 1);
        close(fd);
        g_ops_car_collapsed = (r == 1 && ch == '1') ? 1 : 0;
    } else {
        g_ops_car_collapsed = 0;
    }
}

static void save_collapsed_state(int collapsed) {
    int fd = open(PATH_COLLAPSED_STATE ".tmp", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        char ch = collapsed ? '1' : '0';
        ssize_t w = write(fd, &ch, 1);
        fsync(fd);
        close(fd);
        if (w == 1) {
            rename(PATH_COLLAPSED_STATE ".tmp", PATH_COLLAPSED_STATE);
        }
    }
}

static void hook_create_show_page(void *pm, uint32_t page_id) {
    if (page_id == PAGE_RVC) {
        if (g_dual_active) {
            orig_create_show_page(pm, PAGE_RVC);
            set_ops_bg(0);
            orig_create_show_page(pm, PAGE_OPS);
            enable_rvc_touch_flag(pm);
            set_rvc_panel_shift(RVC_PANEL_DY);
            if (g_hook_log_cnt < 40U) {
                g_hook_log_cnt++;
                log_msg("Show(0xdf) keep dual=1");
            }
            g_log_dirty = 1;
            return;
        }
        orig_create_show_page(pm, PAGE_RVC);
        g_dual_active = 1;
        g_suppress_ops_hide = 1;
        g_car_force_redraw = 0;
        g_arrow_pressed = 0;
        g_dual_open_ms = now_ms();
        set_ops_bg(0);
        orig_create_show_page(pm, PAGE_OPS);
        enable_rvc_touch_flag(pm);
        set_rvc_panel_shift(RVC_PANEL_DY);
        if (g_hook_log_cnt < 40U) {
            g_hook_log_cnt++;
            dump_pm_stack("Show(0xdf+0x1a)", pm);
        }
        g_log_dirty = 1;
        flush_logs_maybe(1);
        return;
    }
    if (page_id == PAGE_OPS) {
        int dual = g_dual_active;
        set_ops_bg(dual ? 0 : 1);
        orig_create_show_page(pm, PAGE_OPS);
        if (dual) {
            enable_rvc_touch_flag(pm);
        }
        if (g_hook_log_cnt < 40U) {
            g_hook_log_cnt++;
            dump_pm_stack(dual ? "Show(0x1a dual=1)" : "Show(0x1a dual=0)", pm);
        }
        g_log_dirty = 1;
        flush_logs_maybe(1);
        return;
    }
    orig_create_show_page(pm, page_id);
}

static void hook_hide_page(void *pm, uint32_t page_id) {
    if (page_id == PAGE_OPS && g_dual_active) {
        uint64_t t = now_ms();
        if (g_suppress_ops_hide && g_dual_open_ms != 0 && (t - g_dual_open_ms) <= 800ULL) {
            g_suppress_ops_hide = 0;
            if (g_hook_log_cnt < 40U) {
                g_hook_log_cnt++;
                log_msg("Hide(0x1a) skipped (init)");
            }
            return;
        }
        g_suppress_ops_hide = 0;
        g_dual_active = 0;
        g_car_force_redraw = 0;
        g_arrow_pressed = 0;
        set_rvc_panel_shift(0);
        orig_hide_page(pm, PAGE_OPS);
        set_ops_bg(1);
        if (g_hook_log_cnt < 40U) {
            g_hook_log_cnt++;
            dump_pm_stack("Hide(0x1a user)", pm);
        }
        flush_logs_maybe(1);
        return;
    }
    if (page_id == PAGE_RVC) {
        int was_dual = g_dual_active;
        g_dual_active = 0;
        g_suppress_ops_hide = 0;
        g_car_force_redraw = 0;
        g_arrow_pressed = 0;
        set_rvc_panel_shift(0);
        if (was_dual) {
            orig_hide_page(pm, PAGE_OPS);
        }
        orig_hide_page(pm, PAGE_RVC);
        set_ops_bg(1);
        if (g_hook_log_cnt < 40U) {
            g_hook_log_cnt++;
            dump_pm_stack("Hide(0xdf)", pm);
        }
        flush_logs_maybe(1);
        return;
    }
    orig_hide_page(pm, page_id);
}

static void hook_page_on_touch(void *pm, uint32_t ev_type, uint32_t *ev) {
    if (g_dual_active && pm && ev) {
        enable_rvc_touch_flag(pm);
        const volatile uint8_t *b = (const volatile uint8_t *)pm;
        uint8_t top = b[0xf0];
        if (top <= 0x1cU) {
            int do_log = (ev[2] != 0U && g_touch_log_cnt < 80U);
            if (do_log) {
                g_touch_log_cnt++;
                log_msg("OnTouch type=0x%x ev=[%u,%u,%u] top=0x%02x",
                        ev_type, ev[0], ev[1], ev[2], (unsigned)top);
            }
            int in_close_x = (ev[0] >= 705U && ev[1] <= 68U);
            for (int idx = (int)top; idx >= 0; idx--) {
                int slot = idx + 1;
                uint8_t pid = b[(size_t)slot * 8U + 4U];
                uint8_t vis = b[(size_t)slot * 8U + 5U];
                uint32_t obj = *(const volatile uint32_t *)(b + (size_t)slot * 8U);
                if (!vis || obj < 0x00010000U || obj >= 0x40000000U) continue;
                /* В совмещённом режиме пропускаем все касания в vcar_ops, кроме крестика X */
                if (pid == PAGE_OPS && !in_close_x) continue;
                uint32_t ev_adj[8];
                uint32_t *call_ev = ev;
                if (pid == PAGE_RVC &&
                    (ev_type == TOUCH_ID_RVC_BACK || ev_type == TOUCH_ID_RVC_BRIGHT ||
                     ev_type == TOUCH_ID_RVC_CONTRAST || ev_type == TOUCH_ID_RVC_COLOUR) &&
                    ev[1] >= (uint32_t)RVC_PANEL_DY) {
                    memcpy(ev_adj, ev, sizeof(ev_adj));
                    ev_adj[1] -= (uint32_t)RVC_PANEL_DY;
                    call_ev = ev_adj;
                }
                typedef int (*touch_fn_t)(void *, uint32_t, uint32_t *);
                uint32_t *vt = *(uint32_t **)(uintptr_t)obj;
                touch_fn_t fn = (touch_fn_t)(uintptr_t)vt[0xacU / 4U];
                int r = fn((void *)(uintptr_t)obj, ev_type, call_ev);
                if (do_log) {
                    uint8_t b5c = *(const volatile uint8_t *)(uintptr_t)(obj + 0x5cU);
                    log_msg("  slotIdx=%d pid=0x%02x b5c=%u -> ret=%d", idx, pid, b5c, r);
                }
                if (r != 0) {
                    if (ev[2] != 0U) g_log_dirty = 1;
                    return;
                }
            }
            if (ev[2] != 0U) g_log_dirty = 1;
            return;
        }
    }
    orig_page_on_touch(pm, ev_type, ev);
    if (g_dual_active && ev && ev[2] != 0U) {
        g_log_dirty = 1;
    }
}

static int hook_is_top_page(void *pm, uint32_t page_id) {
    int res = orig_is_top_page(pm, page_id);
    if (res == 0 && g_dual_active && page_id == PAGE_RVC && pm != NULL) {
        uint8_t idx = *((const volatile uint8_t *)pm + 0xf0U);
        uint8_t top_id = 0xffU;
        if (idx < 0x1dU) {
            top_id = *((const volatile uint8_t *)pm + 0x0cU + (size_t)idx * 8U);
            if (top_id == PAGE_OPS) {
                if (g_top_log_cnt < 30U) {
                    g_top_log_cnt++;
                    log_msg("IsTopPage(0xdf) orig=0 idx=0x%02x top_id=0x%02x -> ret=1", idx, top_id);
                }
                return 1;
            }
        }
        if (g_top_log_cnt < 30U) {
            g_top_log_cnt++;
            log_msg("IsTopPage(0xdf) orig=0 idx=0x%02x top_id=0x%02x -> ret=0", idx, top_id);
        }
    }
    return res;
}

static int hook_touch_passthrough(uint32_t page_id) {
    if (g_dual_active && page_id == PAGE_OPS) {
        if (g_pt_log_cnt < 20U) {
            g_pt_log_cnt++;
            log_msg("TouchPass(0x1a dual=1) -> ret=1");
        }
        return 1;
    }
    return orig_touch_passthrough(page_id);
}

static void apply_car_transform(uint8_t *dst, const uint8_t *src) {
    memcpy(dst, src, 0x5cU);
    int16_t sx = *(const int16_t *)(src + 0x00U);
    int16_t sy = *(const int16_t *)(src + 0x02U);
    const float *m = (const float *)(src + 0x10U);
    float *out_m = (float *)(dst + 0x10U);

    if (g_ops_4k_depth > 0) {
        const float s = OPS_4K_SCALE;
        const float kx = OPS_4K_CX_NEW + s * ((float)sx - OPS_4K_CX_ORIG);
        const float ky = OPS_4K_CY_NEW + s * ((float)sy - OPS_4K_CY_ORIG);

        for (int r = 0; r < 3; r++) {
            float m0 = m[r * 3 + 0];
            float m1 = m[r * 3 + 1];
            float m2 = m[r * 3 + 2];
            out_m[r * 3 + 0] = (s * m0) + (kx * m2);
            out_m[r * 3 + 1] = (s * m1) + (ky * m2);
            out_m[r * 3 + 2] = m2;
        }
    } else {
        const float s = OPS_CAR_SCALE;
        const float kx = OPS_CAR_CX_NEW + s * (OPS_CAR_CY_ORIG - (float)sy);
        const float ky = OPS_CAR_CY_NEW + s * ((float)sx - OPS_CAR_CX_ORIG);

        for (int r = 0; r < 3; r++) {
            float m0 = m[r * 3 + 0];
            float m1 = m[r * 3 + 1];
            float m2 = m[r * 3 + 2];
            out_m[r * 3 + 0] = (-s * m1) + (kx * m2);
            out_m[r * 3 + 1] = ( s * m0) + (ky * m2);
            out_m[r * 3 + 2] = m2;
        }
    }
    *(int16_t *)(dst + 0x00U) = 0;
    *(int16_t *)(dst + 0x02U) = 0;
}

static void hook_img_render(void *node, void *a1, uint32_t a2) {
    if (g_dual_active && g_ops_car_draw_depth > 0 && node) {
        uint32_t nid = *(const volatile uint32_t *)((const uint8_t *)node + 4U);
        /* 1. 4k OPS (только зад) */
        if (nid >= 0x42101606U && nid <= 0x4210160dU) {
            g_ops_mode = OPS_MODE_4K;
            return;
        }
        /* 2. Уникальные фоны 360° (360_bg_* + боковые угловые и средние вдоль дверей) */
        if (nid == 0x021000d1U || nid == 0x42101611U ||
            nid == 0x42101616U || nid == 0x42101617U ||
            nid == 0x4210161aU || nid == 0x4210161bU ||
            (nid >= 0x42101624U && nid <= 0x42101633U) ||
            (nid >= 0x42101658U && nid <= 0x4210165dU) ||
            (nid >= 0x42101682U && nid <= 0x42101687U) ||
            (nid >= 0x421016acU && nid <= 0x421016b1U)) {
            g_ops_mode = OPS_MODE_360;
            return;
        }
        /* 3. Уникальные фоны 8k (8k_bg_hla/vla/vra/hra) */
        if (nid == 0x4210160fU || nid == 0x42101610U ||
            nid == 0x42101614U || nid == 0x42101615U ||
            nid == 0x42101618U || nid == 0x42101619U ||
            nid == 0x42101622U || nid == 0x42101623U) {
            g_ops_mode = OPS_MODE_8K;
            return;
        }
        /* 4. Общие для 8k и 360° центральные фоны (bg_hrm/hlm/vlm/vrm) */
        if (nid == 0x42101612U || nid == 0x42101613U ||
            (nid >= 0x4210161cU && nid <= 0x42101621U)) {
            return;
        }
    }
    orig_img_render(node, a1, a2);
}

static void hook_text_render(void *node, void *a1, uint32_t a2, uint32_t a3) {
    if (g_dual_active && (uintptr_t)node == ADDR_HDR_CHILDREN_1A) {
        return;
    }
    orig_text_render(node, a1, a2, a3);
}

static void hook_node_render(void *node, uint32_t flag) {
    if (g_dual_active && node) {
        uint32_t nid = *(const volatile uint32_t *)((const uint8_t *)node + 4U);
        if (nid == NODE_ID_OPS_RVC_BTN || nid == NODE_ID_OPS_BRK_BTN ||
            nid == NODE_ID_OPS_MUTE_BTN || nid == NODE_ID_OPS_HDR_LINE ||
            nid == NODE_ID_RVC_TOP_BG || nid == NODE_ID_RVC_CLOSE_BTN) {
            return;
        }
        if (nid == NODE_ID_OPS_BAR) {
            uint32_t sub = *(const volatile uint32_t *)((const uint8_t *)node + 8U);
            if (sub == SUB_OPS_BAR_1A) {
                return;
            }
        }
        if (nid == NODE_ID_OPS_HDR_TXT && (uintptr_t)node == ADDR_HDR_CHILDREN_1A) {
            return;
        }
        if (nid == NODE_ID_RVC_PANEL) {
            set_dyn_node_dy(NODE_IDX_RVC_PANEL, RVC_PANEL_DY);
            set_dyn_node_dy(NODE_IDX_RVC_SLIDER, (int16_t)(-RVC_PANEL_DY));
        }
        if (g_ops_car_draw_depth > 0 && nid == NODE_ID_OPS_4K_ROOT) {
            g_ops_4k_depth++;
            orig_node_render(node, flag);
            g_ops_4k_depth--;
            return;
        }
        if (nid == NODE_ID_OPS_CAR) {
            if (g_ops_car_collapsed) {
                return;
            }
            if (g_car_log_cnt < 2U) {
                g_car_log_cnt++;
                log_msg("NodeRender(0x%08x dual=1) transform active", nid);
            }
            uint32_t rflag = flag;
            if (g_car_force_redraw) {
                g_car_force_redraw = 0;
                rflag = 1U;
            }
            g_ops_car_draw_depth++;
            orig_node_render(node, rflag);
            g_ops_car_draw_depth--;
            return;
        }
    }
    orig_node_render(node, flag);
}

static void hook_gl_mvp_build(const void *ctx) {
    if (g_ops_car_draw_depth > 0 && ctx) {
        uint32_t tmp_buf[0x5cU / 4U];
        apply_car_transform((uint8_t *)tmp_buf, (const uint8_t *)ctx);
        orig_gl_mvp_build((const void *)tmp_buf);
        return;
    }
    orig_gl_mvp_build(ctx);
}

static int hook_calc_bbox(uint32_t mode, const void *ctx, float *rect) {
    if (g_ops_car_draw_depth > 0 && ctx) {
        uint32_t tmp_buf[0x5cU / 4U];
        apply_car_transform((uint8_t *)tmp_buf, (const uint8_t *)ctx);
        return orig_calc_bbox(mode, (const void *)tmp_buf, rect);
    }
    return orig_calc_bbox(mode, ctx, rect);
}

static void hook_push_touch(const void *ev) {
    if (g_dual_active && ev) {
        int32_t tx = *(const volatile int32_t *)((const uint8_t *)ev + 0U);
        int32_t ty = *(const volatile int32_t *)((const uint8_t *)ev + 4U);
        uint8_t st = *(const volatile uint8_t *)((const uint8_t *)ev + 8U);
        int in_box = (tx >= 0 && tx <= ARROW_HIT_MAX && ty >= 0 && ty <= ARROW_HIT_MAX);
        int in_rel = (tx >= 0 && tx <= ARROW_RELEASE_MAX && ty >= 0 && ty <= ARROW_RELEASE_MAX);

        if (in_box && st == 1U) {
            g_arrow_pressed = 1;
            return;
        }
        if (g_arrow_pressed) {
            if (st == 1U && !in_box) {
                g_arrow_pressed = 0;
            } else {
                if (st == 3U) {
                    g_arrow_pressed = 0;
                    if (in_rel) {
                        g_ops_car_collapsed = !g_ops_car_collapsed;
                        g_collapsed_save_dirty = 1;
                        g_car_force_redraw = 1;
                        *(volatile uint8_t *)(uintptr_t)(ADDR_DIRTY_SLOT_BM + (SLOT_OPS >> 3)) |=
                            (uint8_t)(1U << (SLOT_OPS & 7U));
                        *(volatile uint8_t *)(uintptr_t)(ADDR_DIRTY_PAGE_BM + (PAGE_OPS >> 3)) |=
                            (uint8_t)(1U << (PAGE_OPS & 7U));
                        *(volatile uint8_t *)(uintptr_t)(ADDR_DIRTY_NODE1_BM + (OPS_CAR_NODE_IDX >> 3)) |=
                            (uint8_t)(1U << (OPS_CAR_NODE_IDX & 7U));
                        *(volatile uint8_t *)(uintptr_t)ADDR_IGDT_DIRTY_FLAG = 1U;
                        *(volatile uint32_t *)(uintptr_t)ADDR_FRAME_DIRTY_FLAG = 1U;
                        if (g_arrow_log_cnt < 60U) {
                            g_arrow_log_cnt++;
                            log_msg("Arrow toggle (%d,%d) -> collapsed=%d",
                                    (int)tx, (int)ty, g_ops_car_collapsed);
                        }
                        g_log_dirty = 1;
                    }
                }
                return;
            }
        }
    }
    orig_push_touch(ev);
}

/* ---------------- OpenGL ES 2.0 отрисовка стрелки сворачивания ---------------- */

typedef struct {
    uint32_t (*CreateShader)(uint32_t);
    void (*ShaderSource)(uint32_t, int32_t, const char * const *, const int32_t *);
    void (*CompileShader)(uint32_t);
    void (*GetShaderiv)(uint32_t, uint32_t, int32_t *);
    uint32_t (*CreateProgram)(void);
    void (*AttachShader)(uint32_t, uint32_t);
    void (*BindAttribLocation)(uint32_t, uint32_t, const char *);
    void (*LinkProgram)(uint32_t);
    void (*GetProgramiv)(uint32_t, uint32_t, int32_t *);
    void (*DeleteShader)(uint32_t);
    void (*UseProgram)(uint32_t);
    int32_t (*GetUniformLocation)(uint32_t, const char *);
    void (*EnableVertexAttribArray)(uint32_t);
    void (*DisableVertexAttribArray)(uint32_t);
    void (*GetVertexAttribiv)(uint32_t, uint32_t, int32_t *);
    void (*VertexAttribPointer)(uint32_t, int32_t, uint32_t, uint8_t, int32_t, const void *);
    void (*Uniform2f)(int32_t, float, float);
    void (*Uniform4f)(int32_t, float, float, float, float);
    void (*GenBuffers)(int32_t, uint32_t *);
    void (*BufferData)(uint32_t, int32_t, const void *, uint32_t);
    void (*BindBuffer)(uint32_t, uint32_t);
    void (*BindFramebuffer)(uint32_t, uint32_t);
    void (*DrawArrays)(uint32_t, int32_t, int32_t);
    void (*Enable)(uint32_t);
    void (*Disable)(uint32_t);
    uint8_t (*IsEnabled)(uint32_t);
    void (*BlendFuncSeparate)(uint32_t, uint32_t, uint32_t, uint32_t);
    void (*GetIntegerv)(uint32_t, int32_t *);
} gl_api_t;

static gl_api_t g_gl;
static volatile int g_gl_init = 0;
static uint32_t g_gl_prog = 0;
static int32_t g_gl_ucol = -1;
static int32_t g_gl_uoff = -1;
static uint32_t g_arrow_vbo = 0;
static float g_vdata[532U * 2U];
static int16_t g_last_360_fdx = 0, g_last_360_fdy = 0;
static int16_t g_last_360_rdx = 0, g_last_360_rdy = 0;
static int g_contour_off_logged = 0;

static void set_ndc_quad(float *dst, float x0, float y0, float x1, float y1,
                         float x2, float y2, float x3, float y3) {
    dst[0] = (x0 / 400.0f) - 1.0f;
    dst[1] = 1.0f - (y0 / 240.0f);
    dst[2] = (x1 / 400.0f) - 1.0f;
    dst[3] = 1.0f - (y1 / 240.0f);
    dst[4] = (x2 / 400.0f) - 1.0f;
    dst[5] = 1.0f - (y2 / 240.0f);
    dst[6] = (x3 / 400.0f) - 1.0f;
    dst[7] = 1.0f - (y3 / 240.0f);
}

static float approx_sqrtf(float x) {
    if (x <= 0.0f) return 0.0f;
    float r = (x > 1.0f) ? x : 1.0f;
    for (int i = 0; i < 12; i++) {
        r = 0.5f * (r + x / r);
    }
    return r;
}

static void seg_normal(float ax, float ay, float bx, float by, float *nx, float *ny) {
    float dx = bx - ax;
    float dy = by - ay;
    float len = approx_sqrtf(dx * dx + dy * dy);
    if (len < 0.001f) {
        *nx = 0.0f;
        *ny = -1.0f;
        return;
    }
    *nx = -dy / len;
    *ny = dx / len;
}

static void build_polyline_strip(float *dst, const float *pts, int n, float half_w) {
    for (int i = 0; i < n; i++) {
        float px = pts[i * 2];
        float py = pts[i * 2 + 1];
        float mx = 0.0f, my = -1.0f;
        float scale = half_w;

        if (i == 0) {
            seg_normal(px, py, pts[2], pts[3], &mx, &my);
        } else if (i == n - 1) {
            seg_normal(pts[(i - 1) * 2], pts[(i - 1) * 2 + 1], px, py, &mx, &my);
        } else {
            float n1x, n1y, n2x, n2y;
            seg_normal(pts[(i - 1) * 2], pts[(i - 1) * 2 + 1], px, py, &n1x, &n1y);
            seg_normal(px, py, pts[(i + 1) * 2], pts[(i + 1) * 2 + 1], &n2x, &n2y);
            float bx = n1x + n2x;
            float by = n1y + n2y;
            float blen = approx_sqrtf(bx * bx + by * by);
            if (blen < 0.001f) {
                mx = n1x;
                my = n1y;
            } else {
                mx = bx / blen;
                my = by / blen;
                float dot = mx * n1x + my * n1y;
                if (dot < 0.5f) dot = 0.5f;
                scale = half_w / dot;
            }
        }

        float ox = mx * scale;
        float oy = my * scale;
        dst[i * 4 + 0] = ((px + ox) / 400.0f) - 1.0f;
        dst[i * 4 + 1] = 1.0f - ((py + oy) / 240.0f);
        dst[i * 4 + 2] = ((px - ox) / 400.0f) - 1.0f;
        dst[i * 4 + 3] = 1.0f - ((py - oy) / 240.0f);
    }
}

static void build_360_contour_verts(int16_t fdx, int16_t fdy, int16_t rdx, int16_t rdy) {
    static const float half_360[28U * 2U] = {
        119.0f,  22.0f, 105.0f,  22.6f,  91.5f,  24.5f,  79.0f,  27.5f,
         68.5f,  31.2f,  59.5f,  35.8f,  65.5f,  47.0f,  55.0f,  56.0f,
         46.0f,  65.0f,  38.0f,  75.0f,  31.0f,  86.0f,  26.0f, 100.0f,
         22.5f, 114.0f,  21.0f, 128.0f,  21.0f, 292.0f,  22.5f, 306.0f,
         25.5f, 320.0f,  30.5f, 334.0f,  37.5f, 347.0f,  46.5f, 358.0f,
         57.0f, 366.0f,  65.5f, 371.0f,  48.5f, 401.9f,  58.5f, 407.2f,
         71.0f, 411.0f,  85.5f, 413.8f, 102.0f, 415.2f, 119.0f, 415.7f
    };
    const float fx = -OPS_CAR_SCALE * (float)fdy;
    const float fy =  OPS_CAR_SCALE * (float)fdx;
    const float rx = -OPS_CAR_SCALE * (float)rdy;
    const float ry =  OPS_CAR_SCALE * (float)rdx;

    float pts_360[55U * 2U];
    for (int i = 0; i < 28; i++) {
        float sx = (i <= 13) ? fx : rx;
        float sy = (i <= 13) ? fy : ry;
        pts_360[i * 2] = half_360[i * 2] + sx;
        pts_360[i * 2 + 1] = half_360[i * 2 + 1] + sy;
    }
    for (int i = 0; i < 26; i++) {
        int k = 26 - i;
        float sx = (k <= 13) ? fx : rx;
        float sy = (k <= 13) ? fy : ry;
        pts_360[(28 + i) * 2] = (238.0f - half_360[k * 2]) + sx;
        pts_360[(28 + i) * 2 + 1] = half_360[k * 2 + 1] + sy;
    }
    pts_360[54 * 2] = pts_360[0];
    pts_360[54 * 2 + 1] = pts_360[1];

    build_polyline_strip(&g_vdata[220U * 2U], pts_360, 55, 1.55f);
    build_polyline_strip(&g_vdata[330U * 2U], pts_360, 55, 0.95f);
}

static int init_gl_arrow_renderer(void) {
    if (g_gl_init > 0) return 1;
    if (g_gl_init < 0) return 0;

    g_gl.CreateShader = (uint32_t (*)(uint32_t))(uintptr_t)dlsym(RTLD_DEFAULT, "glCreateShader");
    g_gl.ShaderSource = (void (*)(uint32_t, int32_t, const char * const *, const int32_t *))(uintptr_t)dlsym(RTLD_DEFAULT, "glShaderSource");
    g_gl.CompileShader = (void (*)(uint32_t))(uintptr_t)dlsym(RTLD_DEFAULT, "glCompileShader");
    g_gl.GetShaderiv = (void (*)(uint32_t, uint32_t, int32_t *))(uintptr_t)dlsym(RTLD_DEFAULT, "glGetShaderiv");
    g_gl.CreateProgram = (uint32_t (*)(void))(uintptr_t)dlsym(RTLD_DEFAULT, "glCreateProgram");
    g_gl.AttachShader = (void (*)(uint32_t, uint32_t))(uintptr_t)dlsym(RTLD_DEFAULT, "glAttachShader");
    g_gl.BindAttribLocation = (void (*)(uint32_t, uint32_t, const char *))(uintptr_t)dlsym(RTLD_DEFAULT, "glBindAttribLocation");
    g_gl.LinkProgram = (void (*)(uint32_t))(uintptr_t)dlsym(RTLD_DEFAULT, "glLinkProgram");
    g_gl.GetProgramiv = (void (*)(uint32_t, uint32_t, int32_t *))(uintptr_t)dlsym(RTLD_DEFAULT, "glGetProgramiv");
    g_gl.DeleteShader = (void (*)(uint32_t))(uintptr_t)dlsym(RTLD_DEFAULT, "glDeleteShader");
    g_gl.UseProgram = (void (*)(uint32_t))(uintptr_t)dlsym(RTLD_DEFAULT, "glUseProgram");
    g_gl.GetUniformLocation = (int32_t (*)(uint32_t, const char *))(uintptr_t)dlsym(RTLD_DEFAULT, "glGetUniformLocation");
    g_gl.EnableVertexAttribArray = (void (*)(uint32_t))(uintptr_t)dlsym(RTLD_DEFAULT, "glEnableVertexAttribArray");
    g_gl.DisableVertexAttribArray = (void (*)(uint32_t))(uintptr_t)dlsym(RTLD_DEFAULT, "glDisableVertexAttribArray");
    g_gl.GetVertexAttribiv = (void (*)(uint32_t, uint32_t, int32_t *))(uintptr_t)dlsym(RTLD_DEFAULT, "glGetVertexAttribiv");
    g_gl.VertexAttribPointer = (void (*)(uint32_t, int32_t, uint32_t, uint8_t, int32_t, const void *))(uintptr_t)dlsym(RTLD_DEFAULT, "glVertexAttribPointer");
    g_gl.Uniform2f = (void (*)(int32_t, float, float))(uintptr_t)dlsym(RTLD_DEFAULT, "glUniform2f");
    g_gl.Uniform4f = (void (*)(int32_t, float, float, float, float))(uintptr_t)dlsym(RTLD_DEFAULT, "glUniform4f");
    g_gl.GenBuffers = (void (*)(int32_t, uint32_t *))(uintptr_t)dlsym(RTLD_DEFAULT, "glGenBuffers");
    g_gl.BufferData = (void (*)(uint32_t, int32_t, const void *, uint32_t))(uintptr_t)dlsym(RTLD_DEFAULT, "glBufferData");
    g_gl.BindBuffer = (void (*)(uint32_t, uint32_t))(uintptr_t)dlsym(RTLD_DEFAULT, "glBindBuffer");
    g_gl.BindFramebuffer = (void (*)(uint32_t, uint32_t))(uintptr_t)dlsym(RTLD_DEFAULT, "glBindFramebuffer");
    g_gl.DrawArrays = (void (*)(uint32_t, int32_t, int32_t))(uintptr_t)dlsym(RTLD_DEFAULT, "glDrawArrays");
    g_gl.Enable = (void (*)(uint32_t))(uintptr_t)dlsym(RTLD_DEFAULT, "glEnable");
    g_gl.Disable = (void (*)(uint32_t))(uintptr_t)dlsym(RTLD_DEFAULT, "glDisable");
    g_gl.IsEnabled = (uint8_t (*)(uint32_t))(uintptr_t)dlsym(RTLD_DEFAULT, "glIsEnabled");
    g_gl.BlendFuncSeparate = (void (*)(uint32_t, uint32_t, uint32_t, uint32_t))(uintptr_t)dlsym(RTLD_DEFAULT, "glBlendFuncSeparate");
    g_gl.GetIntegerv = (void (*)(uint32_t, int32_t *))(uintptr_t)dlsym(RTLD_DEFAULT, "glGetIntegerv");

    if (!g_gl.CreateShader || !g_gl.ShaderSource || !g_gl.CompileShader ||
        !g_gl.GetShaderiv || !g_gl.CreateProgram || !g_gl.AttachShader ||
        !g_gl.BindAttribLocation || !g_gl.LinkProgram || !g_gl.GetProgramiv ||
        !g_gl.DeleteShader || !g_gl.UseProgram || !g_gl.GetUniformLocation ||
        !g_gl.EnableVertexAttribArray || !g_gl.VertexAttribPointer ||
        !g_gl.Uniform2f || !g_gl.Uniform4f || !g_gl.GenBuffers || !g_gl.BufferData ||
        !g_gl.BindBuffer || !g_gl.BindFramebuffer || !g_gl.DrawArrays ||
        !g_gl.Enable || !g_gl.Disable || !g_gl.IsEnabled ||
        !g_gl.BlendFuncSeparate || !g_gl.GetIntegerv) {
        g_gl_init = -1;
        log_msg("GLES2 arrow init failed: missing symbol");
        g_log_dirty = 1;
        return 0;
    }

    static const char vs_src[] =
        "attribute vec2 a_pos;"
        "uniform vec2 u_off;"
        "void main(){ gl_Position = vec4(a_pos + u_off, 0.0, 1.0); }";
    static const char fs_src[] =
        "precision mediump float;"
        "uniform vec4 u_col;"
        "void main(){ gl_FragColor = u_col; }";
    const char *vs_p = vs_src;
    const char *fs_p = fs_src;

    uint32_t vs = g_gl.CreateShader(0x8B31U); /* GL_VERTEX_SHADER */
    uint32_t fs = g_gl.CreateShader(0x8B30U); /* GL_FRAGMENT_SHADER */
    if (!vs || !fs) {
        if (vs) g_gl.DeleteShader(vs);
        if (fs) g_gl.DeleteShader(fs);
        g_gl_init = -1;
        return 0;
    }

    g_gl.ShaderSource(vs, 1, &vs_p, NULL);
    g_gl.CompileShader(vs);
    int32_t ok = 0;
    g_gl.GetShaderiv(vs, 0x8B81U, &ok); /* GL_COMPILE_STATUS */
    if (!ok) {
        g_gl.DeleteShader(vs);
        g_gl.DeleteShader(fs);
        g_gl_init = -1;
        return 0;
    }

    g_gl.ShaderSource(fs, 1, &fs_p, NULL);
    g_gl.CompileShader(fs);
    ok = 0;
    g_gl.GetShaderiv(fs, 0x8B81U, &ok);
    if (!ok) {
        g_gl.DeleteShader(vs);
        g_gl.DeleteShader(fs);
        g_gl_init = -1;
        return 0;
    }

    uint32_t prog = g_gl.CreateProgram();
    if (!prog) {
        g_gl.DeleteShader(vs);
        g_gl.DeleteShader(fs);
        g_gl_init = -1;
        return 0;
    }

    g_gl.AttachShader(prog, vs);
    g_gl.AttachShader(prog, fs);
    g_gl.BindAttribLocation(prog, 0U, "a_pos");
    g_gl.LinkProgram(prog);
    ok = 0;
    g_gl.GetProgramiv(prog, 0x8B82U, &ok); /* GL_LINK_STATUS */
    g_gl.DeleteShader(vs);
    g_gl.DeleteShader(fs);
    if (!ok) {
        g_gl_init = -1;
        return 0;
    }

    const float x0 = (float)ARROW_BOX_X0;
    const float y0 = (float)ARROW_BOX_Y0;
    const float x1 = (float)ARROW_BOX_X1;
    const float y1 = (float)ARROW_BOX_Y1;
    const float bw = 1.5f;

    static const float front_pts[23U * 2U] = {
        71.50f, 102.50f,  48.70f,  86.90f,  53.00f,  79.50f,  58.50f,  73.50f,
        65.50f,  67.80f,  74.50f,  62.90f,  60.00f,  35.80f,  69.00f,  31.20f,
        79.50f,  27.50f,  92.00f,  24.50f, 105.50f,  22.60f, 119.575f, 22.00f,
        133.65f, 22.60f, 147.15f,  24.50f, 159.65f,  27.50f, 170.15f,  31.20f,
        179.15f, 35.80f, 164.65f,  62.90f, 173.65f,  67.80f, 180.65f,  73.50f,
        186.15f, 79.50f, 190.45f,  86.90f, 167.65f, 102.50f
    };
    static const float rear_pts[23U * 2U] = {
        72.50f, 316.80f,  48.10f, 335.10f,  53.50f, 343.20f,  59.50f, 349.00f,
        66.50f, 353.80f,  74.50f, 357.20f,  48.70f, 401.90f,  59.00f, 407.20f,
        71.50f, 411.00f,  86.00f, 413.80f, 102.50f, 415.20f, 119.575f, 415.70f,
        136.65f, 415.20f, 153.15f, 413.80f, 167.65f, 411.00f, 180.15f, 407.20f,
        190.45f, 401.90f, 164.65f, 357.20f, 172.65f, 353.80f, 179.65f, 349.00f,
        185.65f, 343.20f, 191.05f, 335.10f, 166.65f, 316.80f
    };

    static const float half_4k[12U * 2U] = {
        62.0f, 190.5f, 30.5f, 214.0f, 36.5f, 223.5f, 44.0f, 231.0f,
        53.5f, 237.5f, 64.0f, 241.5f, 32.0f, 299.5f, 44.0f, 305.0f,
        59.0f, 309.0f, 77.0f, 312.5f, 98.0f, 314.0f, 119.5f, 314.5f
    };

    float pts_4k[23U * 2U];
    for (int i = 0; i < 12; i++) {
        pts_4k[i * 2] = half_4k[i * 2];
        pts_4k[i * 2 + 1] = half_4k[i * 2 + 1];
    }
    for (int i = 0; i < 11; i++) {
        int k = 10 - i;
        pts_4k[(12 + i) * 2] = 239.0f - half_4k[k * 2];
        pts_4k[(12 + i) * 2 + 1] = half_4k[k * 2 + 1];
    }

    set_ndc_quad(&g_vdata[0U  * 2U], x0, y0, x1, y0, x0, y1, x1, y1);
    set_ndc_quad(&g_vdata[4U  * 2U], x0, y0, x1, y0, x0, y0 + bw, x1, y0 + bw);
    set_ndc_quad(&g_vdata[8U  * 2U], x0, y1 - bw, x1, y1 - bw, x0, y1, x1, y1);
    set_ndc_quad(&g_vdata[12U * 2U], x0, y0, x0 + bw, y0, x0, y1, x0 + bw, y1);
    set_ndc_quad(&g_vdata[16U * 2U], x1 - bw, y0, x1, y0, x1 - bw, y1, x1, y1);
    set_ndc_quad(&g_vdata[20U * 2U], 39.0f, 21.0f, 45.0f, 21.0f, 23.0f, 36.0f, 29.0f, 36.0f);
    set_ndc_quad(&g_vdata[24U * 2U], 23.0f, 36.0f, 29.0f, 36.0f, 39.0f, 51.0f, 45.0f, 51.0f);
    set_ndc_quad(&g_vdata[28U * 2U], 27.0f, 21.0f, 33.0f, 21.0f, 43.0f, 36.0f, 49.0f, 36.0f);
    set_ndc_quad(&g_vdata[32U * 2U], 43.0f, 36.0f, 49.0f, 36.0f, 27.0f, 51.0f, 33.0f, 51.0f);

    build_polyline_strip(&g_vdata[36U  * 2U], front_pts, 23, 1.55f);
    build_polyline_strip(&g_vdata[82U  * 2U], front_pts, 23, 0.95f);
    build_polyline_strip(&g_vdata[128U * 2U], rear_pts,  23, 1.55f);
    build_polyline_strip(&g_vdata[174U * 2U], rear_pts,  23, 0.95f);
    build_360_contour_verts(0, 0, 0, 0);
    build_polyline_strip(&g_vdata[440U * 2U], pts_4k,    23, 1.55f);
    build_polyline_strip(&g_vdata[486U * 2U], pts_4k,    23, 0.95f);

    int32_t prev_vbo = 0;
    g_gl.GetIntegerv(0x8894U, &prev_vbo); /* GL_ARRAY_BUFFER_BINDING */
    uint32_t vbo = 0;
    g_gl.GenBuffers(1, &vbo);
    if (!vbo) {
        g_gl_init = -1;
        return 0;
    }
    g_gl.BindBuffer(0x8892U, vbo);
    g_gl.BufferData(0x8892U, (int32_t)sizeof(g_vdata), g_vdata, 0x88E4U); /* GL_STATIC_DRAW */
    g_gl.BindBuffer(0x8892U, (uint32_t)prev_vbo);

    g_arrow_vbo = vbo;
    g_gl_prog = prog;
    g_gl_ucol = g_gl.GetUniformLocation(prog, "u_col");
    g_gl_uoff = g_gl.GetUniformLocation(prog, "u_off");
    g_gl_init = 1;
    log_msg("GLES2 arrow shader ready (prog=%u ucol=%d uoff=%d vbo=%u)",
            g_gl_prog, (int)g_gl_ucol, (int)g_gl_uoff, g_arrow_vbo);
    g_log_dirty = 1;
    return 1;
}

static void draw_collapse_arrow_gl(int collapsed) {
    if (!init_gl_arrow_renderer() || !g_arrow_vbo) return;

    int32_t prev_fbo = 0;
    int32_t prev_prog = 0;
    int32_t prev_vbo = 0;
    int32_t prev_src_rgb = 0x0302;
    int32_t prev_dst_rgb = 0x0303;
    int32_t prev_src_a = 1;
    int32_t prev_dst_a = 0x0303;
    int32_t prev_a0_en = 0;
    int32_t prev_a1_en = 0;

    g_gl.GetIntegerv(0x8CA6U, &prev_fbo);     /* GL_FRAMEBUFFER_BINDING */
    g_gl.GetIntegerv(0x8B8DU, &prev_prog);    /* GL_CURRENT_PROGRAM */
    g_gl.GetIntegerv(0x8894U, &prev_vbo);     /* GL_ARRAY_BUFFER_BINDING */
    g_gl.GetIntegerv(0x80C9U, &prev_src_rgb); /* GL_BLEND_SRC_RGB */
    g_gl.GetIntegerv(0x80C8U, &prev_dst_rgb); /* GL_BLEND_DST_RGB */
    g_gl.GetIntegerv(0x80CBU, &prev_src_a);   /* GL_BLEND_SRC_ALPHA */
    g_gl.GetIntegerv(0x80CAU, &prev_dst_a);   /* GL_BLEND_DST_ALPHA */
    if (g_gl.GetVertexAttribiv) {
        g_gl.GetVertexAttribiv(0U, 0x8622U, &prev_a0_en); /* GL_VERTEX_ATTRIB_ARRAY_ENABLED */
        g_gl.GetVertexAttribiv(1U, 0x8622U, &prev_a1_en);
    }

    uint8_t prev_blend = g_gl.IsEnabled(0x0BE2U);
    uint8_t prev_scissor = g_gl.IsEnabled(0x0C11U);
    uint8_t prev_depth = g_gl.IsEnabled(0x0B71U);
    uint8_t prev_cull = g_gl.IsEnabled(0x0B44U);

    if (prev_fbo != 0) {
        g_gl.BindFramebuffer(0x8D40U, 0U); /* GL_FRAMEBUFFER */
    }
    g_gl.Disable(0x0C11U); /* GL_SCISSOR_TEST */
    g_gl.Disable(0x0B71U); /* GL_DEPTH_TEST */
    g_gl.Disable(0x0B44U); /* GL_CULL_FACE */
    g_gl.Enable(0x0BE2U);  /* GL_BLEND */
    g_gl.BlendFuncSeparate(0x0302U, 0x0303U, 1U, 0x0303U);
    if (g_gl.DisableVertexAttribArray) {
        g_gl.DisableVertexAttribArray(1U);
    }

    g_gl.BindBuffer(0x8892U, g_arrow_vbo); /* GL_ARRAY_BUFFER */
    g_gl.UseProgram(g_gl_prog);
    g_gl.EnableVertexAttribArray(0U);
    g_gl.VertexAttribPointer(0U, 2, 0x1406U, 0U, 0, (const void *)0); /* GL_FLOAT */

    /* 0. Внешний контур зон парктроников (когда машинка развёрнута) */
    if (!collapsed) {
        int mode = g_ops_mode;
        int16_t fdx = 0, fdy = 0, rdx = 0, rdy = 0, dx4 = 0, dy4 = 0;
        read_switch_dxy(SWITCH_IDX_OPS_FRONT, &fdx, &fdy);
        read_switch_dxy(SWITCH_IDX_OPS_REAR,  &rdx, &rdy);
        read_switch_dxy(SWITCH_IDX_OPS_4K,    &dx4, &dy4);
        if (!g_contour_off_logged) {
            g_contour_off_logged = 1;
            log_msg("OPS contour dxy: mode=%d front=(%d,%d) rear=(%d,%d) 4k=(%d,%d)",
                    mode, (int)fdx, (int)fdy, (int)rdx, (int)rdy, (int)dx4, (int)dy4);
            g_log_dirty = 1;
        }

        const float f_ox  = (-OPS_CAR_SCALE * (float)fdy) / 400.0f;
        const float f_oy  = (-OPS_CAR_SCALE * (float)fdx) / 240.0f;
        const float r_ox  = (-OPS_CAR_SCALE * (float)rdy) / 400.0f;
        const float r_oy  = (-OPS_CAR_SCALE * (float)rdx) / 240.0f;
        const float k4_ox = (OPS_4K_SCALE   * (float)dx4) / 400.0f;
        const float k4_oy = (-OPS_4K_SCALE  * (float)dy4) / 240.0f;

        if (mode == OPS_MODE_360 &&
            (fdx != g_last_360_fdx || fdy != g_last_360_fdy ||
             rdx != g_last_360_rdx || rdy != g_last_360_rdy)) {
            g_last_360_fdx = fdx;
            g_last_360_fdy = fdy;
            g_last_360_rdx = rdx;
            g_last_360_rdy = rdy;
            build_360_contour_verts(fdx, fdy, rdx, rdy);
            g_gl.BufferData(0x8892U, (int32_t)sizeof(g_vdata), g_vdata, 0x88E4U);
        }

        g_gl.Uniform4f(g_gl_ucol, 0.05f, 0.05f, 0.05f, 0.38f);
        if (mode == OPS_MODE_360) {
            g_gl.Uniform2f(g_gl_uoff, 0.0f, 0.0f);
            g_gl.DrawArrays(0x0005U, 220, 110);
        } else if (mode == OPS_MODE_4K) {
            g_gl.Uniform2f(g_gl_uoff, k4_ox, k4_oy);
            g_gl.DrawArrays(0x0005U, 440, 46);
        } else {
            g_gl.Uniform2f(g_gl_uoff, f_ox, f_oy);
            g_gl.DrawArrays(0x0005U, 36, 46);
            g_gl.Uniform2f(g_gl_uoff, r_ox, r_oy);
            g_gl.DrawArrays(0x0005U, 128, 46);
        }

        g_gl.Uniform4f(g_gl_ucol, 0.82f, 0.84f, 0.88f, 0.65f);
        if (mode == OPS_MODE_360) {
            g_gl.Uniform2f(g_gl_uoff, 0.0f, 0.0f);
            g_gl.DrawArrays(0x0005U, 330, 110);
        } else if (mode == OPS_MODE_4K) {
            g_gl.Uniform2f(g_gl_uoff, k4_ox, k4_oy);
            g_gl.DrawArrays(0x0005U, 486, 46);
        } else {
            g_gl.Uniform2f(g_gl_uoff, f_ox, f_oy);
            g_gl.DrawArrays(0x0005U, 82, 46);
            g_gl.Uniform2f(g_gl_uoff, r_ox, r_oy);
            g_gl.DrawArrays(0x0005U, 174, 46);
        }
    }

    /* 1. Полупрозрачный тёмный фон кнопки */
    g_gl.Uniform2f(g_gl_uoff, 0.0f, 0.0f);
    g_gl.Uniform4f(g_gl_ucol, 0.06f, 0.06f, 0.06f, 0.62f);
    g_gl.DrawArrays(0x0005U, 0, 4); /* GL_TRIANGLE_STRIP */

    /* 2. Тонкая светлая рамка (4 стороны) */
    g_gl.Uniform4f(g_gl_ucol, 0.85f, 0.85f, 0.85f, 0.55f);
    g_gl.DrawArrays(0x0005U, 4, 4);
    g_gl.DrawArrays(0x0005U, 8, 4);
    g_gl.DrawArrays(0x0005U, 12, 4);
    g_gl.DrawArrays(0x0005U, 16, 4);

    /* 3. Чёткий белый шеврон '<' (свернуть) или '>' (развернуть) */
    g_gl.Uniform4f(g_gl_ucol, 1.0f, 1.0f, 1.0f, 0.95f);
    if (!collapsed) {
        g_gl.DrawArrays(0x0005U, 20, 4);
        g_gl.DrawArrays(0x0005U, 24, 4);
    } else {
        g_gl.DrawArrays(0x0005U, 28, 4);
        g_gl.DrawArrays(0x0005U, 32, 4);
    }

    g_gl.BindBuffer(0x8892U, (uint32_t)prev_vbo);
    if (g_gl.DisableVertexAttribArray && !prev_a0_en) {
        g_gl.DisableVertexAttribArray(0U);
    }
    if (prev_a1_en) {
        g_gl.EnableVertexAttribArray(1U);
    }
    g_gl.UseProgram((uint32_t)prev_prog);
    g_gl.BlendFuncSeparate((uint32_t)prev_src_rgb, (uint32_t)prev_dst_rgb,
                           (uint32_t)prev_src_a, (uint32_t)prev_dst_a);
    if (prev_blend) g_gl.Enable(0x0BE2U); else g_gl.Disable(0x0BE2U);
    if (prev_scissor) g_gl.Enable(0x0C11U); else g_gl.Disable(0x0C11U);
    if (prev_depth) g_gl.Enable(0x0B71U); else g_gl.Disable(0x0B71U);
    if (prev_cull) g_gl.Enable(0x0B44U); else g_gl.Disable(0x0B44U);
    if (prev_fbo != 0) {
        g_gl.BindFramebuffer(0x8D40U, (uint32_t)prev_fbo);
    }
}

static void install_arm_jump(uintptr_t addr, void *target) {
    volatile uint32_t *p = (volatile uint32_t *)addr;
    p[0] = 0xe51ff004U; /* ldr pc, [pc, #-4] */
    p[1] = (uint32_t)(uintptr_t)target;
    __builtin___clear_cache((char *)addr, (char *)(addr + 8U));
}

static void install_dual_hooks_once(const char *stage) {
    if (g_hooks_done) return;

    pthread_mutex_lock(&g_init_lock);
    if (!g_hooks_done) {
        uint32_t w_c0 = *(volatile uint32_t *)ADDR_CREATE_SHOW_PAGE;
        uint32_t w_c1 = *(volatile uint32_t *)(ADDR_CREATE_SHOW_PAGE + 4U);
        uint32_t w_h0 = *(volatile uint32_t *)ADDR_HIDE_PAGE;
        uint32_t w_h1 = *(volatile uint32_t *)(ADDR_HIDE_PAGE + 4U);
        uint32_t w_o0 = *(volatile uint32_t *)ADDR_PAGE_ON_TOUCH;
        uint32_t w_o1 = *(volatile uint32_t *)(ADDR_PAGE_ON_TOUCH + 4U);
        uint32_t w_t0 = *(volatile uint32_t *)ADDR_IS_TOP_PAGE;
        uint32_t w_t1 = *(volatile uint32_t *)(ADDR_IS_TOP_PAGE + 4U);
        uint32_t w_p0 = *(volatile uint32_t *)ADDR_TOUCH_PASS_CHK;
        uint32_t w_p1 = *(volatile uint32_t *)(ADDR_TOUCH_PASS_CHK + 4U);
        uint32_t w_ir0 = *(volatile uint32_t *)ADDR_IMG_RENDER;
        uint32_t w_ir1 = *(volatile uint32_t *)(ADDR_IMG_RENDER + 4U);
        uint32_t w_tr0 = *(volatile uint32_t *)ADDR_TEXT_RENDER;
        uint32_t w_tr1 = *(volatile uint32_t *)(ADDR_TEXT_RENDER + 4U);
        uint32_t w_n0 = *(volatile uint32_t *)ADDR_NODE_RENDER;
        uint32_t w_n1 = *(volatile uint32_t *)(ADDR_NODE_RENDER + 4U);
        uint32_t w_pt0 = *(volatile uint32_t *)ADDR_PUSH_TOUCH;
        uint32_t w_pt1 = *(volatile uint32_t *)(ADDR_PUSH_TOUCH + 4U);
        uint32_t w_g0 = *(volatile uint32_t *)ADDR_GL_MVP_BUILD;
        uint32_t w_g1 = *(volatile uint32_t *)(ADDR_GL_MVP_BUILD + 4U);
        uint32_t w_b0 = *(volatile uint32_t *)ADDR_CALC_BBOX;
        uint32_t w_b1 = *(volatile uint32_t *)(ADDR_CALC_BBOX + 4U);
        uint32_t w_arr = *(volatile uint32_t *)(ADDR_PAGE_TBL_1A + 12U);

        log_msg("install stage=%s c=[%08x %08x] ir=[%08x %08x] tr=[%08x %08x] n=[%08x %08x] pt=[%08x %08x] g=[%08x %08x] b=[%08x %08x] arr=%08x",
                stage, w_c0, w_c1, w_ir0, w_ir1, w_tr0, w_tr1, w_n0, w_n1, w_pt0, w_pt1, w_g0, w_g1, w_b0, w_b1, w_arr);

        if (w_c0 != 0xe92d41f0U || w_c1 != 0xe59f5f9cU ||
            w_h0 != 0xe92d4010U || w_h1 != 0xe1a03000U ||
            w_o0 != 0xe92d40f8U || w_o1 != 0xe5d040f0U ||
            w_t0 != 0xe92d41f0U || w_t1 != 0xe1a06000U ||
            w_p0 != 0xe92d4010U || w_p1 != 0xe1a04000U ||
            w_ir0 != 0xe92d4ff0U || w_ir1 != 0xe24dd074U ||
            w_tr0 != 0xe92d4ff0U || w_tr1 != 0xe24dd084U ||
            w_n0 != 0xe92d4ff0U || w_n1 != 0xe24dd094U ||
            w_pt0 != 0xe92d4070U || w_pt1 != 0xe59f4040U ||
            w_g0 != 0xe92d4ff0U || w_g1 != 0xe59f43e0U ||
            w_b0 != 0xe92d4ff0U || w_b1 != 0xe1a06000U ||
            w_arr != ADDR_WIDGET_ARR_1A) {
            log_msg("signature mismatch, aborting hooks");
            g_hooks_done = -1;
            pthread_mutex_unlock(&g_init_lock);
            flush_logs_maybe(1);
            return;
        }

        if (make_rwx(ADDR_CREATE_SHOW_PAGE, 8U) != 0 ||
            make_rwx(ADDR_HIDE_PAGE, 8U) != 0 ||
            make_rwx(ADDR_PAGE_ON_TOUCH, 8U) != 0 ||
            make_rwx(ADDR_IS_TOP_PAGE, 8U) != 0 ||
            make_rwx(ADDR_TOUCH_PASS_CHK, 8U) != 0 ||
            make_rwx(ADDR_IMG_RENDER, 8U) != 0 ||
            make_rwx(ADDR_TEXT_RENDER, 8U) != 0 ||
            make_rwx(ADDR_NODE_RENDER, 8U) != 0 ||
            make_rwx(ADDR_PUSH_TOUCH, 8U) != 0 ||
            make_rwx(ADDR_GL_MVP_BUILD, 8U) != 0 ||
            make_rwx(ADDR_CALC_BBOX, 8U) != 0 ||
            make_rwx(ADDR_MAP_SLOT_1A, 4U) != 0 ||
            make_rwx(ADDR_PAGE_TBL_1A, 16U) != 0) {
            log_msg("mprotect failed errno=%d", errno);
            g_hooks_done = -1;
            pthread_mutex_unlock(&g_init_lock);
            flush_logs_maybe(1);
            return;
        }

        /* В совмещённом режиме скрываем только [0] фон (800x480), оставляя индексы [1..11] и заголовок [5] нетронутыми для vcar_ops */
        memcpy(g_ops_tree_nobg, (const void *)(uintptr_t)ADDR_WIDGET_ARR_1A, sizeof(g_ops_tree_nobg));
        g_ops_tree_nobg[0U] = 0U;
        g_ops_tree_nobg[1U] = 0x0f000000U;
        g_ops_tree_nobg[2U] = 0U;

        *(volatile uint8_t *)ADDR_MAP_SLOT_1A = SLOT_OPS;
        *(volatile uint8_t *)ADDR_PAGE_TBL_1A = SLOT_OPS;

        install_arm_jump(ADDR_CREATE_SHOW_PAGE, (void *)&hook_create_show_page);
        install_arm_jump(ADDR_HIDE_PAGE, (void *)&hook_hide_page);
        install_arm_jump(ADDR_PAGE_ON_TOUCH, (void *)&hook_page_on_touch);
        install_arm_jump(ADDR_IS_TOP_PAGE, (void *)&hook_is_top_page);
        install_arm_jump(ADDR_TOUCH_PASS_CHK, (void *)&hook_touch_passthrough);
        install_arm_jump(ADDR_IMG_RENDER, (void *)&hook_img_render);
        install_arm_jump(ADDR_TEXT_RENDER, (void *)&hook_text_render);
        install_arm_jump(ADDR_NODE_RENDER, (void *)&hook_node_render);
        install_arm_jump(ADDR_PUSH_TOUCH, (void *)&hook_push_touch);
        install_arm_jump(ADDR_GL_MVP_BUILD, (void *)&hook_gl_mvp_build);
        install_arm_jump(ADDR_CALC_BBOX, (void *)&hook_calc_bbox);

        load_collapsed_state();
        g_hooks_done = 1;
        log_msg("hooks installed ok (dual + touch pass + car xform + mib2 ui + contour, collapsed=%d)",
                g_ops_car_collapsed);
    }
    pthread_mutex_unlock(&g_init_lock);
    flush_logs_maybe(1);
}

/* ---------------- Перехваты LD_PRELOAD (QCoreApplication / libEGL) ---------------- */

void *_ZN16QCoreApplicationC1ERiPPc(void *self, int *argc, char **argv) {
    void *(*fn)(void *, int *, char **) =
        (void *(*)(void *, int *, char **))resolve_next_sym(
            &real_qt_app_ctor, "_ZN16QCoreApplicationC1ERiPPc");
    void *ret = fn ? fn(self, argc, argv) : self;
    if (check_is_hmi()) {
        install_dual_hooks_once("QCoreApplication");
    }
    return ret;
}

EGLBoolean eglInitialize(EGLDisplay dpy, EGLint *major, EGLint *minor) {
    EGLBoolean (*fn)(EGLDisplay, EGLint *, EGLint *) =
        (EGLBoolean (*)(EGLDisplay, EGLint *, EGLint *))resolve_next_sym(
            &real_eglInitialize, "eglInitialize");
    if (!fn) return 0;

    EGLBoolean ret = fn(dpy, major, minor);
    if (check_is_hmi()) {
        install_dual_hooks_once("eglInitialize");
    }
    return ret;
}

EGLBoolean eglSwapBuffers(EGLDisplay dpy, EGLSurface surface) {
    EGLBoolean (*fn)(EGLDisplay, EGLSurface) =
        (EGLBoolean (*)(EGLDisplay, EGLSurface))resolve_next_sym(
            &real_eglSwapBuffers, "eglSwapBuffers");
    if (!fn) return 0;

    if (check_is_hmi()) {
        if (!g_hooks_done) {
            install_dual_hooks_once("eglSwapBuffers");
        }
        if (!g_boot_confirmed) {
            pthread_mutex_lock(&g_init_lock);
            if (!g_boot_confirmed) {
                g_boot_confirmed = 1;
                unlink("/pss1/ops_boot_try");
                log_msg("boot confirmed on first eglSwapBuffers");
            }
            pthread_mutex_unlock(&g_init_lock);
            flush_logs_maybe(1);
        }
        if (g_hooks_done == 1 && g_dual_active) {
            draw_collapse_arrow_gl(g_ops_car_collapsed);
        }
    }
    EGLBoolean ret = fn(dpy, surface);
    if (g_collapsed_save_dirty) {
        g_collapsed_save_dirty = 0;
        save_collapsed_state(g_ops_car_collapsed);
    }
    if (g_log_dirty) {
        g_log_dirty = 0;
        flush_logs_maybe(0);
    }
    return ret;
}
