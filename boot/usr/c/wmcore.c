/* Quiddre VEK OS —— wmcore：外壳观感层的实现（QK 0.3 / MONRO 第一步）
 *
 * 四套取值不是随手挑的：
 *   W  深海蓝底、直角偏方、蓝色强调              —— 类 Windows
 *   Ma 云白底、圆角大、留白多、系统蓝             —— 类 macOS
 *   Ub 紫夜底、橙强调、圆角中档                   —— 类 Ubuntu（Yaru）
 *   Ho 云白底、超大圆角、卡片留白最宽、鸿蒙蓝      —— 类鸿蒙
 *
 * 选壳只有一条路：命令行写 qk.shell=W|Ma|Ub|Ho，内核把它塞进环境变量
 * QK_SHELL，桌面起来时读一次。不写就保持原来的观感，老机器升级不会变脸。
 */
#include "libc.h"
#include "qkui.h"

static const struct qk_theme g_th[QK_SHELL_N] = {
    /* shell label          idx light rad  pad  sh   accent   */
    { "W",  "类 Windows",   1,  0,   55,  100, 100, 0x5AA9FFu },
    { "Ma", "类 macOS",     8,  1,  145,  120,  80, 0x0A84FFu },
    { "Ub", "类 Ubuntu",    5,  0,   95,  100, 115, 0xE95420u },
    { "Ho", "类鸿蒙",       8,  1,  260,  135,  70, 0x0A59F7u },
};

const struct qk_theme *qk_theme_get(int shell) {
    if (shell < 0 || shell >= QK_SHELL_N) {
        shell = QK_SHELL_W;
    }
    return &g_th[shell];
}

const char *qk_shell_name(int shell) {
    return qk_theme_get(shell)->shell;
}

static int eq_ci(const char *a, const char *b) {
    while (*a && *b) {
        char x = *a, y = *b;
        if (x >= 'A' && x <= 'Z') x = (char)(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = (char)(y - 'A' + 'a');
        if (x != y) {
            return 0;
        }
        a++;
        b++;
    }
    return *a == 0 && *b == 0;
}

int qk_shell_by_name(const char *s) {
    if (!s) {
        return -1;
    }
    if (eq_ci(s, "W") || eq_ci(s, "win") || eq_ci(s, "windows")) {
        return QK_SHELL_W;
    }
    if (eq_ci(s, "Ma") || eq_ci(s, "mac") || eq_ci(s, "macos")) {
        return QK_SHELL_MA;
    }
    if (eq_ci(s, "Ub") || eq_ci(s, "ubuntu")) {
        return QK_SHELL_UB;
    }
    if (eq_ci(s, "Ho") || eq_ci(s, "harmony") || eq_ci(s, "hongmeng")) {
        return QK_SHELL_HO;
    }
    return -1;
}

/* 返回 -1 表示没指定（保持原样），非负就是指定的壳 */
int qk_shell_from_env(void) {
    char *v = getenv("QK_SHELL");
    if (!v || !v[0]) {
        return -1;
    }
    return qk_shell_by_name(v);
}

/* ---------------- 窗口装饰：每个壳一份 ----------------
 * slot 是按 kind 查槽位：0 缩、1 放、2 关；槽位 0 永远最靠锚点。
 * Ma 把红绿灯放左边、顺序按关/缩/放；其余三壳放右边、顺序按缩/放/关。
 */
static const struct wm_decor g_dec[QK_SHELL_N] = {
    /* shell 名字       角 左 距 径 风格 居中 槽位         标题条底色 贴边    阈值 */
    { "W  直角办公",    10, 0, 22, 9, 0, 0, { 2, 1, 0 }, 0x16243Cu, WM_SNAP_HALF,  20 },
    { "Ma 红绿灯左置",   22, 1, 20, 6, 1, 1, { 1, 2, 0 }, 0x16243Cu, WM_SNAP_FULL,  18 },
    { "Ub 橙色 Yaru",   13, 0, 22, 8, 3, 0, { 2, 1, 0 }, 0x2C0F14u, WM_SNAP_GNOME, 20 },
    { "Ho 胶囊端口",     26, 0, 22, 9, 2, 1, { 2, 1, 0 }, 0x16243Cu, WM_SNAP_CARD,  22 },
};

/* shell < 0 表示没指定壳：给一份和原来一模一样的装饰，升级不换脸 */
static const struct wm_decor g_dec_legacy = {
    "legacy 原样", 14, 0, 22, 9, 0, 0, { 2, 1, 0 }, 0x16243Cu, WM_SNAP_NONE, 20
};

void wm_decor_get(int shell, struct wm_decor *d) {
    if (!d) {
        return;
    }
    if (shell < 0 || shell >= QK_SHELL_N) {
        *d = g_dec_legacy;
        return;
    }
    *d = g_dec[shell];
}
