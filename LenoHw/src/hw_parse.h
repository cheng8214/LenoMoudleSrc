/*
 * hw_parse.h -- 纯字节解析（hw_parse.c）的对外声明
 *
 * 说明（2026-11-29 补回）：源码树里这个头文件丢了（build_dll.bat 因此直接编不过：
 *   hw_parse.c:4:10: fatal error: hw_parse.h: No such file or directory）。
 *   声明就是下面三个函数，签名以 hw_parse.c 的实现为准（调用方 hw_dev.c 只用这三个）。
 *
 * 约定（与实现一致）：
 *   · 三个函数都返回 1 = 解析成功、0 = 数据不认识/长度不够（**不抛异常、不写半截结果**）
 *   · 输出参数可以为 NULL（调用方只关心其中一两项时）
 */
#ifndef HW_PARSE_H
#define HW_PARSE_H

#ifdef __cplusplus
extern "C" {
#endif

/* ATA SMART 数据块（512 字节）→ 温度(℃) / 通电小时 / 坏属性个数
 *   t: 读回的数据；cch: 字节数（至少 2 + 30*12）
 *   tempC 取 194/190 属性的 raw[0]；poh 取 9 号属性的 4 字节小端 */
int HwParseAtaSmart(const unsigned char *t, int cch, int *tempC, int *poh, int *badAttrs);

/* NVMe SMART/Health 日志（512 字节）→ 温度(℃) / 健康百分比 / 通电小时 */
int HwParseNvmeLog(const unsigned char *log, int cch, int *tempC, int *healthPct, int *poh);
/* ★ 2026-11-30：ATA 累计写入量（属性 241，单位 512 字节）；0 = 表里没这个属性 */
int HwParseAtaWrittenLba(const unsigned char *blob512, int cch, unsigned long long *lba);

/* 温度描述符（SCSI/SMART 返回的 28 字节起）→ 温度(℃) / 临界温度(℃) */
int HwParseTempDesc(const unsigned char *b, int cch, int *tempC, int *crit);

#ifdef __cplusplus
}
#endif

#endif /* HW_PARSE_H */
