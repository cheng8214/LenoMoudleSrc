/*
 * hw_parse.c -- 纯字节解析，供 hw_dev.c 调用，也可被 selftest 单独喂数据
 */
#include "hw_parse.h"

/* ATA SMART 属性区（512 字节）：偏移 2 起每 12 字节一条
 *   e[0]=属性 id，e[1..2]=flag（小端 16 位），**e[3]=当前值 normalized（100=正常）**，
 *   e[4]=最差值，e[5..10]=raw 6 字节（小端）
 *   ★ 2026-11-30 实测踩坑：normalized 在 e[3]，不是 e[2]（e[1..2] 是 flag）。
 *     本机 ST3250318AS：id9 raw=0x8B11=35601 小时、id194 raw[0]=0x1F=31℃、
 *     id199 normalized=200（有些盘用 200 当"完美"）✓
 * 健康度口径：取**关键属性的最小 normalized 值**（CrystalDiskInfo 的近似），100 = 未劣化；
 *   有 231(SSD 剩余寿命)/233(磨损余量) 时用它的 raw（通常就是百分比）。原来是
 *   "坏属性个数 × 拍脑袋 20 分"，会凭空给出 80 这种数字 */
int HwParseAtaSmart(const unsigned char *t, int cch, int *tempC, int *poh, int *healthPct)
{
    int i, seen = 0, tC = -1, hours = -1, worst = 100, life = -1;
    if (!t || cch < 2 + 30 * 12) return 0;
    for (i = 0; i < 30; i++) {
        const unsigned char *e = t + 2 + i * 12;
        unsigned char id = e[0];
        const unsigned char *raw = e + 5;
        unsigned char norm = e[3];
        if (id == 0) break;
        seen++;
        if (id == 194 || id == 190) {
            if (raw[0] > 0 && raw[0] < 120) tC = raw[0];
        } else if (id == 9) {
            hours = raw[0] | (raw[1] << 8) | (raw[2] << 16) | ((int)raw[3] << 24);
        } else if (id == 5 || id == 187 || id == 197 || id == 198 || id == 199) {
            if (norm > 0 && norm < worst) worst = norm;      /* normalized 越大越好 */
        } else if (id == 231 || id == 233) {                 /* SSD 剩余寿命 / 磨损余量 */
            if (raw[0] <= 100) life = raw[0];
        }
    }
    if (!seen) return 0;
    if (tempC)    *tempC = tC;
    if (poh)      *poh = hours;
    if (healthPct) *healthPct = (life >= 0 && life < worst) ? life : worst;
    return 1;
}

/* ★ 2026-11-30：ATA 属性的累计写入量（属性 241 = Total LBAs Written，6 字节小端，单位 512 字节）。
 *   机械盘/老 SSD 没有 NVMe 的 log page，只能走这条；返回 0 = 表里没有这个属性 ✓ */
int HwParseAtaWrittenLba(const unsigned char *t, int cch, unsigned long long *lba)
{
    int i, seen = 0;
    if (!t || cch < 2 + 30 * 12) return 0;
    for (i = 0; i < 30; i++) {
        const unsigned char *e = t + 2 + i * 12;
        if (e[0] == 0) break;
        seen++;
        if (e[0] == 241) {
            unsigned long long v = 0;
            int k;
            for (k = 5; k >= 0; k--) v = (v << 8) | (unsigned long long)e[5 + k];
            if (lba) *lba = v;
          return 1;
        }
    }
    (void)seen;
    return 0;
}

int HwParseTempDesc(const unsigned char *b, int cch, int *tempC, int *crit)
{
    int cnt, t;
    if (!b || cch < 28) return 0;
    cnt = b[12] | (b[13] << 8);
    t   = (short)(b[26] | (b[27] << 8));
    if (cnt == 0 || t < -40 || t > 150) return 0;
    if (tempC) *tempC = t;
    if (crit)  *crit  = b[8] | (b[9] << 8);
    return 1;
}

/* NVMe SMART/Health Information Log（page 0x02）字段偏移 —— 按 NVMe 规范 Figure：
 *   00      Critical Warning
 *   01..02  Composite Temperature（Kelvin，小端 16 位）
 *   03      Available Spare（%）
 *   04      Available Spare Threshold（%）
 *   05      Percentage Used（%）      ← ★ 2026-11-30 原来错写成 0x15
 *   20..2F  Data Units Read（128 位，单位 512000 字节）
 *   30..3F  Data Units Written       ← ★ 原来错写成 0x90（那是 Unsafe Shutdowns）
 *   80..8F  Power On Hours           ← ★ 原来错写成 0x78（那是 Power Cycles 中间）
 *   实测（aigo NVMe）：log[0]=0(无警告) log[1..2]=3A 01 → 314K = 41℃、
 *   log[3]=0x64(100% 余量) log[4]=0x3F log[5]=0x01(已用 1%) ✓ */
int HwParseNvmeLog(const unsigned char *log, int cch, int *tempC, int *healthPct, int *poh)
{
    int k;
    unsigned int hours;
    if (!log || cch < 132) return 0;
    k = log[1] | (log[2] << 8);
    if (tempC)     *tempC = (k > 200 && k < 400) ? k - 273 : -1;
    if (healthPct) *healthPct = 100 - (int)log[5];
    hours = (unsigned int)log[128] | ((unsigned int)log[129] << 8)
          | ((unsigned int)log[130] << 16) | ((unsigned int)log[131] << 24);
    if (poh)       *poh = (hours > 0x7FFFFFFFu) ? -1 : (int)hours;
    return 1;
}
