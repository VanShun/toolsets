/**
 * @file    entry.c
 * @author  herongshun
 * @date    2026-12-17
 * @brief   ADB 日志导出工具独立运行入口(薄壳)
 *          仅独立构建(tools/adbexport/build.bat)编译本文件, 合集版不编译
 */

#include <windows.h>
#include <stdint.h>
#include <string.h>
#include "tool_adbexport.h"

/* -------------------------------------------------------------------------- */
/*  外部函数                                                                   */
/* -------------------------------------------------------------------------- */

/**
 * @brief   独立运行入口
 * @param   h_inst      当前应用实例句柄
 * @param   h_prev      前一实例句柄(未使用)
 * @param   p_cmd_line  命令行(未使用)
 * @param   cmd_show    初始显示状态(未使用)
 * @return  消息循环退出码
 */
int WINAPI WinMain(HINSTANCE h_inst, HINSTANCE h_prev, char *p_cmd_line, int cmd_show)
{
    MSG msg;

    (void)h_prev;
    (void)p_cmd_line;
    (void)cmd_show;

    memset(&msg, 0, sizeof(msg));

    tool_adbexport_open(h_inst, NULL);

    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    return (int)msg.wParam;
}
