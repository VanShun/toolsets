/**
 * @file    export_util.h
 * @author  herongshun
 * @date    2026-12-17
 * @brief   日志导出纯逻辑接口(无界面/无IO依赖, 可单测)
 *          设备文件清单解析(epoch|path)、时间解析与格式化、时间范围计算、
 *          导出目标路径拼接(全部/gps_app -> gps_app.exe)、额外路径拆分
 */

#ifndef EXPORT_UTIL_H
#define EXPORT_UTIL_H

#include <stdint.h>

/* -------------------------------------------------------------------------- */
/*  宏定义                                                                     */
/* -------------------------------------------------------------------------- */
#define EXU_PATH_MAX        512u    /**< 路径宽字符容量 */
#define EXU_FILE_MAX        20000u  /**< 清单条目上限 */
#define EXU_EXTRA_MAX       8u      /**< 额外路径条数上限 */

/** 时间范围模式 */
typedef enum EXU_RANGE_E_TAG
{
    EXU_RANGE_LAST10M = 0,   /**< 最近10分钟 */
    EXU_RANGE_LAST1H,        /**< 最近1小时 */
    EXU_RANGE_TODAY,         /**< 今天 */
    EXU_RANGE_ALL,           /**< 全部 */
    EXU_RANGE_CUSTOM,        /**< 指定时间段 */
    EXU_RANGE_COUNT          /**< 模式数 */
} EXU_RANGE_E;

/* -------------------------------------------------------------------------- */
/*  类型定义                                                                    */
/* -------------------------------------------------------------------------- */

/** 设备文件条目 */
typedef struct EXU_FILE_TAG
{
    int64_t  mtime;              /**< 修改时间(epoch秒) */
    char     path[EXU_PATH_MAX]; /**< 设备绝对路径(UTF-8) */
} EXU_FILE_T;

/* -------------------------------------------------------------------------- */
/*  外部函数                                                                   */
/* -------------------------------------------------------------------------- */

/**
 * @brief   解析"find|xargs stat -c '%Y|%n'"输出为文件清单
 * @param   p_text    [in]  输出文本(UTF-8, 可含CR)
 * @param   text_len  [in]  长度
 * @param   p_files   [out] 文件数组
 * @param   cap       [in]  容量
 * @return  解析出的条目数
 */
uint32_t exu_parse_stat_list(const char *p_text, uint32_t text_len,
                             EXU_FILE_T *p_files, uint32_t cap);

/**
 * @brief   时间格式化(本地时区) "yyyy-MM-dd HH:mm:ss"
 * @param   epoch [in]  秒
 * @param   p_out [out] 输出
 * @param   cap   [in]  容量(宽字符)
 * @return  无
 */
void exu_format_dt(int64_t epoch, wchar_t *p_out, uint32_t cap);

/**
 * @brief   解析 "yyyy-MM-dd HH:mm:ss" 为本地时区epoch
 * @param   p_text  [in]  文本(容忍'-' '/' 及空格)
 * @param   p_epoch [out] epoch秒
 * @return  1: 成功; 0: 失败
 */
uint8_t exu_parse_dt(const wchar_t *p_text, int64_t *p_epoch);

/**
 * @brief   当前本地epoch秒
 * @param   无
 * @return  epoch
 */
int64_t exu_now(void);

/**
 * @brief   本地"今天零点"的epoch秒
 * @param   无
 * @return  epoch
 */
int64_t exu_today_start(void);

/**
 * @brief   按模式计算时间范围
 * @param   mode        模式
 * @param   now         当前epoch
 * @param   custom_start 指定模式起始
 * @param   custom_end   指定模式结束
 * @param   p_start     [out] 起始(含); EXU_RANGE_ALL 时为0
 * @param   p_end       [out] 结束(含)
 * @return  无
 */
void exu_compute_range(EXU_RANGE_E mode, int64_t now, int64_t custom_start,
                       int64_t custom_end, int64_t *p_start, int64_t *p_end);

/**
 * @brief   拼接导出目标路径
 *          proc为空/"全部"/"ALL" -> src 本身;
 *          proc含'/' -> 视为绝对路径;
 *          否则子目录 = proc + ".exe"(已含.exe则原样)
 * @param   p_src  [in]  日志根目录
 * @param   p_proc [in]  进程配置
 * @param   p_out  [out] 目标路径
 * @param   cap    [in]  容量(宽字符)
 * @return  无
 */
void exu_build_target(const wchar_t *p_src, const wchar_t *p_proc,
                      wchar_t *p_out, uint32_t cap);

/**
 * @brief   拆分额外路径(分号/逗号/换行分隔, 去首尾空白)
 * @param   p_text [in]  文本(可为NULL)
 * @param   p_paths [out] [EXU_EXTRA_MAX][EXU_PATH_MAX] 二维数组(宽字符)
 * @param   max    [in]  条数上限
 * @return  条数
 */
uint32_t exu_split_paths(const wchar_t *p_text,
                         wchar_t p_paths[][EXU_PATH_MAX], uint32_t max);

/**
 * @brief   生成导出目录名(不含路径): adb_export_<序列号>_<yyyyMMdd_HHmmss>
 * @param   p_serial [in]  序列号(可含非法文件名字符, 自动清洗)
 * @param   now      [in]  epoch
 * @param   p_out    [out] 名称
 * @param   cap      [in]  容量
 * @return  无
 */
void exu_make_export_name(const wchar_t *p_serial, int64_t now,
                          wchar_t *p_out, uint32_t cap);

#endif /* EXPORT_UTIL_H */
