#include "k.h"
#include "io.h"

/* 第十七批：CMOS 实时钟。只读，不做闹钟。 */

static int cmos(int reg) {
    outb(0x70, (uint8_t)reg);
    return (int)inb(0x71);
}

static int bcd2bin(int v) {
    return (v & 0x0F) + ((v >> 4) * 10);
}

/* 等 UIP（更新进行中）清零，避免读到半截时间 */
static void rtc_settle(void) {
    for (int i = 0; i < 100000; i++) {
        if ((cmos(0x0A) & 0x80) == 0) {
            return;
        }
    }
}

int rtc_read(struct rtc_time *t) {
    if (!t) {
        return 0;
    }
    rtc_settle();
    int sec = cmos(0x00), min = cmos(0x02), hour = cmos(0x04);
    int day = cmos(0x07), mon = cmos(0x08), year = cmos(0x09);
    int wday = cmos(0x06);

    int regb = cmos(0x0B);
    if ((regb & 0x04) == 0) { /* 不是二进制就是 BCD */
        sec = bcd2bin(sec);
        min = bcd2bin(min);
        hour = bcd2bin(hour & 0x7F) | (hour & 0x80);
        day = bcd2bin(day);
        mon = bcd2bin(mon);
        year = bcd2bin(year);
        wday = bcd2bin(wday);
    }
    if ((regb & 0x02) == 0 && (hour & 0x80)) { /* 12 小时制 -> 24 */
        hour = ((hour & 0x7F) + 12) % 24;
    }
    t->sec = sec;
    t->min = min;
    t->hour = hour & 0x7F;
    t->day = day;
    t->mon = mon;
    t->year = 2000 + year;
    t->wday = wday;
    return 1;
}


/* CMOS 里存的是 UTC，界面上要显示本地时间：东八区，整 8 小时进位。
   跨日、跨月、跨年、星期都要跟着走，不然界面上会出现 25 点这种时间。 */
static int mon_days(int year, int mon) {
    static const int d[13] = {0, 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (mon < 1 || mon > 12) {
        return 31;
    }
    if (mon == 2) {
        int leap = (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
        return leap ? 29 : 28;
    }
    return d[mon];
}

#define RTC_TZ_HOURS 8

void rtc_local(struct rtc_time *t) {
    if (!t) {
        return;
    }
    int hh = t->hour + RTC_TZ_HOURS;
    while (hh >= 24) {
        hh -= 24;
        t->day++;
        t->wday = (t->wday + 1) % 7;
        if (t->day > mon_days(t->year, t->mon)) {
            t->day = 1;
            t->mon++;
            if (t->mon > 12) {
                t->mon = 1;
                t->year++;
            }
        }
    }
    t->hour = hh;
}
