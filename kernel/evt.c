#include "k.h"

/*
 * QK 0.3：桌面上那层画布浮层要能被点。
 *
 * dsk 在卡片内容区收到点击，就塞一条事件给这块画布的主人（91 号 evt_post），
 * 画布程序自己用 92 号 evt_get 取出来 —— 内核只当一间 8 格的收发室，不解释语义。
 * kind：1 = 按下，2 = 松开；x/y 是画布局部坐标（dsk 已经减掉了卡片位置）。
 */

#define EVT_RING 8

struct evt {
    int kind;
    int x;
    int y;
};

struct evtq {
    int head;
    int tail;
    struct evt it[EVT_RING];
};

static struct evtq g_evtq[SCHED_TASKS];

int evt_post(int tid, int kind, int x, int y) {
    if (tid < 0 || tid >= SCHED_TASKS) {
        return -1;
    }
    if (sched_state(tid) == 0) {
        return -2;
    }
    struct evtq *q = &g_evtq[tid];
    int next = (q->head + 1) % EVT_RING;
    if (next == q->tail) {
        /* 满了就丢最老的一条：点击事件丢一两个不会让程序错乱 */
        q->tail = (q->tail + 1) % EVT_RING;
    }
    q->it[q->head].kind = kind;
    q->it[q->head].x = x;
    q->it[q->head].y = y;
    q->head = next;
    return 0;
}

/* 取一条：没有返回 0，有就写进 out（3 个 int）并返回 1 */
int evt_get(int tid, int *out) {
    if (tid < 0 || tid >= SCHED_TASKS || !out) {
        return 0;
    }
    struct evtq *q = &g_evtq[tid];
    if (q->tail == q->head) {
        return 0;
    }
    out[0] = q->it[q->tail].kind;
    out[1] = q->it[q->tail].x;
    out[2] = q->it[q->tail].y;
    q->tail = (q->tail + 1) % EVT_RING;
    return 1;
}

/* 任务退出时清干净，别让复用槽位的新任务捡到旧点击 */
void evt_drop(int tid) {
    if (tid < 0 || tid >= SCHED_TASKS) {
        return;
    }
    g_evtq[tid].head = 0;
    g_evtq[tid].tail = 0;
}
