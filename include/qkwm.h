/* Quiddre VEK OS —— wmcore：窗口装饰协议
 *
 * 这层管"一个窗口长什么样、端口在哪、点哪儿算点到"，不管窗口里画什么。
 * 每个壳给一份 wm_decor，绘制与点击都从同一份表里取几何，
 * 所以换壳不会出现"看着在这儿、点在那儿"。
 */
#ifndef QKWM_H
#define QKWM_H

struct wm_decor {
    const char *name;   /* 装饰名，日志用 */
    int corner;         /* 窗口圆角 */
    int btn_left;       /* 1 = 三端口在左（macOS 风） */
    int btn_gap;        /* 端口中心间距 */
    int btn_r;          /* 端口半径 */
    int style;          /* 0 深底圆环符号 / 1 红绿灯实心 / 2 浅底强调环 */
    int title_center;   /* 1 = 标题居中，0 = 靠左带竖条 */
    int slot[3];        /* 端口位置索引：按 kind（0 缩 1 放 2 关）查到槽位 0..2 */
    unsigned bar;       /* 标题条底色（浅色模式会被 lc() 统一换算） */
    int snap;           /* 贴边策略，见下面 WM_SNAP_* */
    int snap_px;        /* 贴边判定阈值：鼠标拖着窗口离屏幕边多近才算贴边 */
};

/* 贴边策略：松手那一刻按壳的规矩把窗口摆好 */
#define WM_SNAP_NONE  0   /* 不吸附，松手就停在原地 */
#define WM_SNAP_HALF  1   /* 左右各半屏（类 Windows） */
#define WM_SNAP_FULL  2   /* 顶到上边就放满可视区（类 macOS） */
#define WM_SNAP_GNOME 3   /* 左右半屏 + 顶部放满（类 Ubuntu/GNOME） */
#define WM_SNAP_CARD  4   /* 卡片吸附：贴边留边距，不占满（类鸿蒙） */

void wm_decor_get(int shell, struct wm_decor *d);

#endif
