// src/shared/time.ts
// 全应用统一的日志时间：东八区（北京时间），不再用 UTC。
// 之前主进程日志是 toISOString()（UTC，差 8 小时），和界面/诊断日志对不上。

const OFFSET_MS = 8 * 60 * 60 * 1000;

function shifted(d: Date): Date {
  return new Date(d.getTime() + OFFSET_MS);
}

const p2 = (n: number): string => String(n).padStart(2, '0');

/** `2026-12-26T13:15:57.123+08:00` */
export function formatBeijing(d: Date = new Date()): string {
  const t = shifted(d);
  const ms = String(t.getUTCMilliseconds()).padStart(3, '0');
  return (
    `${t.getUTCFullYear()}-${p2(t.getUTCMonth() + 1)}-${p2(t.getUTCDate())}` +
    `T${p2(t.getUTCHours())}:${p2(t.getUTCMinutes())}:${p2(t.getUTCSeconds())}.${ms}+08:00`
  );
}

/** `2026-12-26`（东八区日期，日志文件名用） */
export function beijingDay(d: Date = new Date()): string {
  return formatBeijing(d).slice(0, 10);
}

/** `13:15:57.123`（东八区时刻，诊断日志用） */
export function beijingTime(d: Date = new Date()): string {
  return formatBeijing(d).slice(11, 23);
}
