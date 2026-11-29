/*
 * hw_parse.c -- 纯字节解析，供 hw_dev.c 调用，也可被 selftest 单独喂数据
 */
#include "hw_parse.h"

int HwParseAtaSmart(const unsigned char *t, int cch, int *tempC, int *poh, int *badAttrs)
{
    int i, seen = 0, tC = -1, hours = -1, bad = 0;
    if (!t || cch < 2 + 30 * 12) return 0;
    for (i = 0; i < 30; i++) {
        const unsigned char *e = t + 2 + i * 12;
        unsigned char id = e[0];
        const unsigned char *raw = e + 5;
        if (id == 0) break;
        seen++;
        if (id == 194 || id == 190) {
            if (raw[0] > 0 && raw[0] < 120) tC = raw[0];
        } else if (id == 9) {
            hours = raw[0] | (raw[1] << 8) | (raw[2] << 16) | ((int)raw[3] << 24);
        } else if (id == 5 || id == 197 || id == 198 || id == 199) {
            if (raw[0] | raw[1] | raw[2] | raw[3]) bad++;
        }
    }
    if (!seen) return 0;
    if (tempC)    *tempC = tC;
    if (poh)      *poh = hours;
    if (badAttrs) *badAttrs = bad;
    return 1;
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

int HwParseNvmeLog(const unsigned char *log, int cch, int *tempC, int *healthPct, int *poh)
{
    int k;
    if (!log || cch < 132) return 0;
    k = log[1] | (log[2] << 8);
    if (tempC)     *tempC = (k > 200 && k < 400) ? k - 273 : -1;
    if (healthPct) *healthPct = 100 - (int)log[21];
    if (poh)       *poh = log[120] | (log[121] << 8) | (log[122] << 16) | ((int)log[123] << 24);
    return 1;
}
