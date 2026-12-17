/**
 * @file    adb_proc.h
 * @author  herongshun
 * @date    2026-12-17
 * @brief   ADB 进程与会话封装(纯C, 无界面依赖)
 *          - adb 可执行文件自动查找(任意目录可运行)
 *          - 设备枚举(adb devices -l)
 *          - 通用命令捕获执行(adb pull 等)
 *          - 交互 shell 会话: 管道子进程 + OpenWrt 登录序列(root/密码)
 *            提示驱动 + 超时兜底; 命令以行首结束标记收口
 */

#ifndef ADB_PROC_H
#define ADB_PROC_H

#include <stdint.h>

/* -------------------------------------------------------------------------- */
/*  宏定义                                                                     */
/* -------------------------------------------------------------------------- */
#define ADBP_DEV_MAX        16u     /**< 设备枚举上限 */
#define ADBP_SERIAL_MAX     64u     /**< 序列号宽字符容量 */
#define ADBP_STATE_MAX      24u     /**< 设备状态宽字符容量 */
#define ADBP_DESC_MAX       128u    /**< 设备描述宽字符容量 */
#define ADBP_ERR_MAX        256u    /**< 错误文本宽字符容量 */
#define ADBP_PATH_MAX       512u    /**< 路径宽字符容量 */

/* -------------------------------------------------------------------------- */
/*  类型定义                                                                    */
/* -------------------------------------------------------------------------- */

/** 设备条目 */
typedef struct ADBP_DEV_TAG
{
    wchar_t serial[ADBP_SERIAL_MAX];   /**< 序列号 */
    wchar_t state[ADBP_STATE_MAX];     /**< 状态(device/offline/unauthorized...) */
    wchar_t desc[ADBP_DESC_MAX];       /**< 附加描述(product:model:...) */
} ADBP_DEV_T;

/** 交互 shell 会话句柄(不透明) */
typedef struct ADBP_SH_TAG *ADBP_SH;

/* -------------------------------------------------------------------------- */
/*  外部函数                                                                   */
/* -------------------------------------------------------------------------- */

/**
 * @brief   自动查找本机 adb.exe(任意目录可运行)
 *          查找顺序: 配置提示路径 -> exe同目录 -> exe目录\platform-tools ->
 *                    PATH(SearchPath) -> ANDROID_HOME/ANDROID_SDK_ROOT ->
 *                    %LOCALAPPDATA%\Android\Sdk\platform-tools
 * @param   p_hint [in]  配置路径(可为NULL/空)
 * @param   p_out  [out] 找到的完整路径
 * @param   cap    [in]  容量(宽字符)
 * @return  1: 找到; 0: 未找到
 */
uint8_t adbp_find_adb(const wchar_t *p_hint, wchar_t *p_out, uint32_t cap);

/**
 * @brief   枚举设备(adb devices -l)
 * @param   p_adb   [in]  adb 路径
 * @param   p_devs  [out] 设备数组
 * @param   cap     [in]  数组容量
 * @param   p_count [out] 设备数
 * @param   p_err   [out] 失败原因(可为NULL)
 * @param   err_cap [in]  失败原因容量
 * @return  0: 成功; -1: 失败
 */
int32_t adbp_list_devices(const wchar_t *p_adb, ADBP_DEV_T *p_devs, uint32_t cap,
                          uint32_t *p_count, wchar_t *p_err, uint32_t err_cap);

/**
 * @brief   执行命令并捕获合并输出(stdout+stderr, UTF-8字节)
 * @param   p_cmdline [in]  完整命令行
 * @param   timeout_ms [in] 超时毫秒
 * @param   p_out     [out] 输出缓冲(字节)
 * @param   out_cap   [in]  容量
 * @param   p_out_len [out] 实际长度(不含终结)
 * @return  进程退出码(超时返回-1)
 */
int32_t adbp_run(const wchar_t *p_cmdline, uint32_t timeout_ms,
                 char *p_out, uint32_t out_cap, uint32_t *p_out_len);

/**
 * @brief   adb pull 导出(设备路径 -> 本地目录, 目录名由adb保留)
 * @param   p_adb     [in]  adb 路径
 * @param   p_serial  [in]  设备序列号(空=不限)
 * @param   p_dev     [in]  设备文件/目录路径
 * @param   p_local   [in]  本地目标目录(须已存在)
 * @param   p_err     [out] 失败原因(可为NULL)
 * @param   err_cap   [in]  容量
 * @return  0: 成功; -1: 失败
 */
int32_t adbp_pull(const wchar_t *p_adb, const wchar_t *p_serial,
                  const wchar_t *p_dev, const wchar_t *p_local,
                  wchar_t *p_err, uint32_t err_cap);

/**
 * @brief   打开交互 shell 会话(含可选登录序列)
 * @param   p_adb        [in] adb 路径
 * @param   p_serial     [in] 设备序列号(空=默认设备)
 * @param   p_user       [in] 登录账号(空=不登录)
 * @param   p_pwd        [in] 登录密码(可空)
 * @param   pwd_wait_ms  [in] 等密码提示超时(毫秒, 0=缺省8000)
 * @return  会话句柄; NULL=失败
 */
ADBP_SH adbp_sh_open(const wchar_t *p_adb, const wchar_t *p_serial,
                     const wchar_t *p_user, const wchar_t *p_pwd,
                     uint32_t pwd_wait_ms);

/**
 * @brief   会话内执行命令(单行, 不支持交互), 阻塞至结束标记或超时
 * @param   h        [in]  会话
 * @param   p_cmd    [in]  命令(UTF-8, 不含换行)
 * @param   p_out    [out] 输出(UTF-8字节, 已剥除命令回显与结束标记)
 * @param   out_cap  [in]  容量
 * @param   p_out_len [out] 长度
 * @param   timeout_ms [in] 超时毫秒
 * @return  0: 正常收口; -1: 超时/会话失效
 */
int32_t adbp_sh_run(ADBP_SH h, const char *p_cmd,
                    char *p_out, uint32_t out_cap, uint32_t *p_out_len,
                    uint32_t timeout_ms);

/**
 * @brief   关闭会话(退出shell/杀进程/回收线程)
 * @param   h 会话(可为NULL)
 * @return  无
 */
void adbp_sh_close(ADBP_SH h);

#endif /* ADB_PROC_H */
