/**
 * @file    export_job.h
 * @author  herongshun
 * @date    2026-12-17
 * @brief   日志导出作业接口(后台线程执行, 无界面依赖)
 *          设备shell登录 -> 读取设备时间 -> 按时间范围列出文件 ->
 *          adb pull 到本地暂存目录 -> 可选zip压缩 -> 返回结果目录
 */

#ifndef EXPORT_JOB_H
#define EXPORT_JOB_H

#include <stdint.h>
#include "adb_proc.h"
#include "export_util.h"

/* -------------------------------------------------------------------------- */
/*  类型定义                                                                    */
/* -------------------------------------------------------------------------- */

/** 导出配置 */
typedef struct EXPORT_CFG_TAG
{
    wchar_t  adb[ADBP_PATH_MAX];          /**< adb 路径 */
    wchar_t  serial[ADBP_SERIAL_MAX];     /**< 设备序列号 */
    wchar_t  user[64];                    /**< 登录账号(可空) */
    wchar_t  pwd[64];                     /**< 登录密码 */
    wchar_t  src[EXU_PATH_MAX];           /**< 日志根目录(设备) */
    wchar_t  proc[EXU_PATH_MAX];          /**< 进程/子目录(全部=根目录) */
    wchar_t  extra[EXU_PATH_MAX * 2u];    /**< 额外文件路径文本(分号分隔, 可空) */
    wchar_t  out_dir[EXU_PATH_MAX];       /**< 本机输出目录 */
    uint32_t range_mode;                  /**< EXU_RANGE_E */
    wchar_t  start_text[32];              /**< 指定时间段起始(文本) */
    wchar_t  end_text[32];                /**< 指定时间段结束(文本) */
    uint8_t  zip;                         /**< 1=导出后压缩为zip */
} EXPORT_CFG_T;

/**
 * @brief 日志回调(工作线程上下文; UI实现须自行投递到界面线程)
 * @param p_line 一行日志
 * @param p_user 用户指针
 * @return 无
 */
typedef void (*EXPORT_LOG_FN)(const wchar_t *p_line, void *p_user);

/**
 * @brief 进度回调
 * @param done  已完成数
 * @param total 总数(0=未知)
 * @param p_user 用户指针
 * @return 无
 */
typedef void (*EXPORT_PROGRESS_FN)(uint32_t done, uint32_t total, void *p_user);

/* -------------------------------------------------------------------------- */
/*  外部函数                                                                   */
/* -------------------------------------------------------------------------- */

/**
 * @brief   执行导出作业(阻塞, 应在工作线程调用)
 * @param   p_cfg      [in]  配置
 * @param   p_cancel   [in]  取消标志(1=请求停止)
 * @param   pfn_log    [in]  日志回调(可NULL)
 * @param   pfn_prog   [in]  进度回调(可NULL)
 * @param   p_user     [in]  回调用户指针
 * @param   p_result   [out] 结果路径(暂存目录或zip; 失败时为已有部分目录)
 * @param   cap        [in]  结果路径容量(宽字符)
 * @return  0: 成功; -1: 失败; -2: 用户取消
 */
int32_t export_job_run(const EXPORT_CFG_T *p_cfg, volatile long *p_cancel,
                       EXPORT_LOG_FN pfn_log, EXPORT_PROGRESS_FN pfn_prog,
                       void *p_user, wchar_t *p_result, uint32_t cap);

/**
 * @brief   递归删除目录(失败忽略)
 * @param   p_dir 目录
 * @return  无
 */
void export_job_delete_tree(const wchar_t *p_dir);

#endif /* EXPORT_JOB_H */
