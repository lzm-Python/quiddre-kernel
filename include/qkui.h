/* Quiddre VEK OS —— wmcore：外壳观感层
 *
 * MONRO 四壳（W / Ma / Ub / Ho）第一步只干一件事：
 * 让同一颗内核、同一个桌面壳，能按壳换一套"长相"——
 * 壁纸主题、圆角尺度、强调色、卡面留白、投影浓度。
 *
 * 这一层不认识窗口，也不碰输入，纯参数；壳自己的窗口协议以后逐壳搬。
 */
#ifndef QKUI_H
#define QKUI_H

struct qk_theme {
    const char *shell;   /* W / Ma / Ub / Ho */
    const char *label;   /* 人类看的名字 */
    int theme_idx;       /* 壁纸主题编号，对齐 dsk 的 12 套 */
    int light;           /* 1 = 浅色模式 */
    int radius_pct;      /* 圆角尺度百分比：100 = 原来那样 */
    int pad_pct;         /* 卡面留白百分比 */
    int shadow_pct;      /* 投影浓度百分比 */
    unsigned accent;     /* 强调色 */
};

enum { QK_SHELL_W = 0, QK_SHELL_MA, QK_SHELL_UB, QK_SHELL_HO, QK_SHELL_N };

const struct qk_theme *qk_theme_get(int shell);
int qk_shell_by_name(const char *s);
const char *qk_shell_name(int shell);
int qk_shell_from_env(void);

#include "qkwm.h"

#endif
