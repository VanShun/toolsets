/**
 * @file    tool_adbexport.h
 * @author  herongshun
 * @date    2026-12-17
 * @brief   ADB 日志/文件导出工具入口声明
 */

#ifndef TOOL_ADBEXPORT_H
#define TOOL_ADBEXPORT_H

#include <windows.h>

/* -------------------------------------------------------------------------- */
/*  外部函数                                                                   */
/* -------------------------------------------------------------------------- */

/**
 * @brief   打开 ADB 日志导出工具窗口
 * @param   h_inst  应用实例句柄
 * @param   h_owner 所有者窗口句柄(仅调用语境, 窗口无属主)
 * @return  无
 */
void tool_adbexport_open(HINSTANCE h_inst, HWND h_owner);

#endif /* TOOL_ADBEXPORT_H */
