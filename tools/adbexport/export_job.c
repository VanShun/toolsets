/**
 * @file    export_job.c
 * @author  herongshun
 * @date    2026-12-17
 * @brief   日志导出作业实现
 *          流程: 登录shell -> 设备时间 -> 时间范围 -> 列出文件(epoch|path)
 *          -> 逐文件 adb pull 保持相对路径 -> 可选zip -> 返回结果路径
 */

#include <windows.h>
#include <shlobj.h>
#include <shellapi.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>
#include "export_job.h"

/* -------------------------------------------------------------------------- */
/*  宏定义                                                                     */
/* -------------------------------------------------------------------------- */
#define JB_CMD_MAX          1400u    /**< 设备命令缓冲(字节) */
#define JB_PULL_TIMEOUT_MS  0u       /**< pull不限时 */
#define JB_LIST_TIMEOUT_MS  60000u   /**< 文件清单超时 */
#define JB_CMD_TIMEOUT_MS   30000u   /**< 常规命令超时 */

/* -------------------------------------------------------------------------- */
/*  模块内部全局变量                                                           */
/* -------------------------------------------------------------------------- */

static volatile long *g_jb_cancel = NULL;            /**< 取消标志 */
static EXPORT_LOG_FN  g_jb_log_fn = NULL;           /**< 日志回调 */
static void          *g_jb_user = NULL;             /**< 回调用户指针 */

/* -------------------------------------------------------------------------- */
/*  内部私有函数: 日志与回调                                                   */
/* -------------------------------------------------------------------------- */

/**
 * @brief   输出一行日志
 * @param   p_fmt 格式串(wsprintf风格, 上限1024字符)
 * @return  无
 */
static void jb_log(const wchar_t *p_fmt, ...)
{
    wchar_t line[1024];
    va_list args;

    va_start(args, p_fmt);
    (void)wvsprintfW(&line[0], p_fmt, args);
    va_end(args);
    if (g_jb_log_fn != NULL) {
        g_jb_log_fn(&line[0], g_jb_user);
    }
}

/**
 * @brief   取消请求检查
 * @return  1: 已请求取消
 */
static uint8_t jb_cancelled(void)
{
    return ((g_jb_cancel != NULL) && (*g_jb_cancel != 0)) ? 1u : 0u;
}

/* -------------------------------------------------------------------------- */
/*  内部私有函数: 路径工具                                                     */
/* -------------------------------------------------------------------------- */

/**
 * @brief   递归建目录(已存在成功)
 * @param   p_dir 目录
 * @return  无
 */
static void jb_mkdirs(const wchar_t *p_dir)
{
    (void)SHCreateDirectoryExW(NULL, p_dir, NULL);
}

/**
 * @brief   局域网路径拼接
 * @param   p_out [out] 结果
 * @param   cap   [in]  容量
 * @param   p_a   [in]  前段
 * @param   p_b   [in]  后段(可空)
 * @return  无
 */
static void jb_join(wchar_t *p_out, uint32_t cap, const wchar_t *p_a,
                    const wchar_t *p_b)
{
    (void)lstrcpynW(p_out, (p_a != NULL) ? p_a : L"", (int)cap);
    if ((p_b != NULL) && (p_b[0] != L'\0')) {
        uint32_t len = (uint32_t)lstrlenW(p_out);

        if ((len > 0u) && (p_out[len - 1u] != L'\\') && (p_out[len - 1u] != L'/')) {
            (void)lstrcatW(p_out, L"\\");
        }
        (void)lstrcatW(p_out, p_b);
    }
}

/**
 * @brief   取路径文件名部分
 * @param   p_path 路径
 * @return  文件名起始指针(路径内)
 */
static const wchar_t *jb_basename(const wchar_t *p_path)
{
    const wchar_t *p_last = p_path;
    const wchar_t *p = p_path;

    while (*p != L'\0') {
        if ((*p == L'\\') || (*p == L'/')) {
            p_last = p + 1;
        }
        p++;
    }

    return p_last;
}

/**
 * @brief   递归删除目录树(失败忽略)
 * @param   p_dir 目录
 * @return  无
 */
void export_job_delete_tree(const wchar_t *p_dir)
{
    wchar_t pattern[EXU_PATH_MAX + 8u];
    WIN32_FIND_DATAW fd;
    HANDLE h_find = INVALID_HANDLE_VALUE;

    if ((p_dir == NULL) || (p_dir[0] == L'\0')) {
        return;
    }
    (void)wsprintfW(&pattern[0], L"%s\\*", p_dir);
    h_find = FindFirstFileW(&pattern[0], &fd);
    if (h_find != INVALID_HANDLE_VALUE) {
        do {
            wchar_t child[EXU_PATH_MAX];

            if ((lstrcmpW(&fd.cFileName[0], L".") == 0) ||
                (lstrcmpW(&fd.cFileName[0], L"..") == 0)) {
                continue;
            }
            jb_join(&child[0], EXU_PATH_MAX, p_dir, &fd.cFileName[0]);
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0u) {
                export_job_delete_tree(&child[0]);
            } else {
                (void)SetFileAttributesW(&child[0], FILE_ATTRIBUTE_NORMAL);
                (void)DeleteFileW(&child[0]);
            }
        } while (FindNextFileW(h_find, &fd) != 0);
        (void)FindClose(h_find);
    }
    (void)RemoveDirectoryW(p_dir);
}

/**
 * @brief   宽字符转UTF-8(截断保护)
 * @param   p_text 宽字符
 * @param   p_out  输出
 * @param   cap    容量
 * @return  写入字节数
 */
static uint32_t jb_w2u8(const wchar_t *p_text, char *p_out, uint32_t cap)
{
    int32_t n = WideCharToMultiByte(CP_UTF8, 0u, p_text, -1, p_out, (int32_t)cap,
                                    NULL, NULL);

    return (n > 0) ? (uint32_t)(n - 1) : 0u;
}

/* -------------------------------------------------------------------------- */
/*  内部私有函数: 设备命令                                                     */
/* -------------------------------------------------------------------------- */

/**
 * @brief   读取设备当前epoch(失败返回0)
 * @param   sh 会话
 * @return  epoch; 0=失败
 */
static int64_t jb_device_now(ADBP_SH sh)
{
    static char out[256];
    uint32_t out_len = 0u;
    int64_t v = 0;
    uint32_t i = 0u;

    if (adbp_sh_run(sh, "date +%s", &out[0], (uint32_t)sizeof(out), &out_len,
                    JB_CMD_TIMEOUT_MS) != 0) {
        return 0;
    }
    for (i = 0u; i < out_len; i++) {
        char ch = out[i];

        if ((ch >= '0') && (ch <= '9')) {
            v = (v * 10) + (ch - '0');
        } else if (v > 0) {
            break;
        }
    }

    return (v > 1000000) ? v : 0;
}

/**
 * @brief   判断设备路径类型(D=目录 F=文件 X=不存在)
 * @param   sh    会话
 * @param   p_dev 设备路径(宽字符)
 * @return  'D'/'F'/'X'
 */
static char jb_dev_type(ADBP_SH sh, const wchar_t *p_dev)
{
    char dev_u8[EXU_PATH_MAX];
    char cmd[JB_CMD_MAX];
    char out[64];
    uint32_t out_len = 0u;

    (void)jb_w2u8(p_dev, &dev_u8[0], EXU_PATH_MAX);
    (void)wsprintfA(&cmd[0], "if [ -d \"%s\" ]; then echo D; elif [ -e \"%s\" ]; then echo F; else echo X; fi",
                    &dev_u8[0], &dev_u8[0]);
    if (adbp_sh_run(sh, &cmd[0], &out[0], (uint32_t)sizeof(out), &out_len,
                    JB_CMD_TIMEOUT_MS) != 0) {
        return 'X';
    }
    if (out_len > 0u) {
        if (out[0] == 'D') {
            return 'D';
        }
        if (out[0] == 'F') {
            return 'F';
        }
    }

    return 'X';
}

/* -------------------------------------------------------------------------- */
/*  内部私有函数: 拉取与压缩                                                   */
/* -------------------------------------------------------------------------- */

/**
 * @brief   整体拉取一个设备路径(文件或目录)到暂存目录
 * @param   p_cfg   配置
 * @param   sh      会话(判类型)
 * @param   p_dev   设备路径
 * @param   p_stage 暂存目录
 * @param   p_label 日志标签
 * @return  0: 成功; -1: 失败
 */
static int32_t jb_pull_whole(const EXPORT_CFG_T *p_cfg, ADBP_SH sh,
                             const wchar_t *p_dev, const wchar_t *p_stage,
                             const wchar_t *p_label)
{
    char type = jb_dev_type(sh, p_dev);
    wchar_t err[ADBP_ERR_MAX];

    if (type == 'X') {
        jb_log(L"[警告] 设备路径不存在: %s (%s)", p_dev, p_label);
        return -1;
    }
    jb_log(L"[信息] 拉取%s: %s", p_label, p_dev);
    if (adbp_pull(&p_cfg->adb[0], &p_cfg->serial[0], p_dev, p_stage,
                  &err[0], ADBP_ERR_MAX) != 0) {
        jb_log(L"[错误] 拉取失败: %s -> %s", p_dev, &err[0]);
        return -1;
    }

    return 0;
}

/**
 * @brief   压缩暂存目录为zip(tar优先, PowerShell兜底)
 * @param   p_stage 暂存目录
 * @param   p_zip   目标zip
 * @return  0: 成功; -1: 失败
 */
static int32_t jb_make_zip(const wchar_t *p_stage, const wchar_t *p_zip)
{
    wchar_t tar[EXU_PATH_MAX];
    wchar_t sys_root[EXU_PATH_MAX];
    wchar_t cmd[EXU_PATH_MAX * 3u];
    static char out[64u * 1024u];
    uint32_t out_len = 0u;
    DWORD rl = GetEnvironmentVariableW(L"SystemRoot", &sys_root[0], EXU_PATH_MAX);
    int32_t rc = -1;

    (void)DeleteFileW(p_zip);
    if ((rl > 0u) && (rl < EXU_PATH_MAX)) {
        (void)wsprintfW(&tar[0], L"%s\\System32\\tar.exe", &sys_root[0]);
        if (GetFileAttributesW(&tar[0]) != INVALID_FILE_ATTRIBUTES) {
            (void)wsprintfW(&cmd[0], L"\"%s\" -a -c -f \"%s\" -C \"%s\" .",
                            &tar[0], p_zip, p_stage);
            rc = adbp_run(&cmd[0], 0u, &out[0], (uint32_t)sizeof(out), &out_len);
            if ((rc == 0) && (GetFileAttributesW(p_zip) != INVALID_FILE_ATTRIBUTES)) {
                return 0;
            }
        }
    }
    /* 兜底: Compress-Archive */
    (void)wsprintfW(&cmd[0],
                    L"powershell -NoProfile -ExecutionPolicy Bypass -Command "
                    L"\"Compress-Archive -Path '%s\\*' -DestinationPath '%s' -Force\"",
                    p_stage, p_zip);
    rc = adbp_run(&cmd[0], 0u, &out[0], (uint32_t)sizeof(out), &out_len);
    if ((rc == 0) && (GetFileAttributesW(p_zip) != INVALID_FILE_ATTRIBUTES)) {
        return 0;
    }

    return -1;
}

/* -------------------------------------------------------------------------- */
/*  外部函数                                                                   */
/* -------------------------------------------------------------------------- */

int32_t export_job_run(const EXPORT_CFG_T *p_cfg, volatile long *p_cancel,
                       EXPORT_LOG_FN pfn_log, EXPORT_PROGRESS_FN pfn_prog,
                       void *p_user, wchar_t *p_result, uint32_t cap)
{
    wchar_t now_name[96];
    wchar_t stage[EXU_PATH_MAX];
    wchar_t zip_path[EXU_PATH_MAX];
    wchar_t main_target[EXU_PATH_MAX];
    wchar_t extras[EXU_EXTRA_MAX][EXU_PATH_MAX];
    uint32_t extra_count = 0u;
    ADBP_SH sh = NULL;
    int64_t now_dev = 0;
    int64_t range_start = 0;
    int64_t range_end = 0;
    EXPORT_CFG_T cfg_copy;
    EXU_FILE_T *p_files = NULL;
    uint32_t file_count = 0u;
    uint32_t sel_count = 0u;
    uint32_t i = 0u;
    int32_t ret = 0;

    g_jb_cancel = p_cancel;
    g_jb_log_fn = pfn_log;
    g_jb_user = p_user;

    if ((p_cfg == NULL) || (p_result == NULL) || (cap < 8u)) {
        return -1;
    }
    p_result[0] = L'\0';
    cfg_copy = *p_cfg;
    if ((cfg_copy.adb[0] == L'\0') || (cfg_copy.serial[0] == L'\0') ||
        (cfg_copy.src[0] == L'\0') || (cfg_copy.out_dir[0] == L'\0')) {
        jb_log(L"[错误] 配置不完整(adb/设备/日志目录/输出目录)");
        return -1;
    }

    /* 指定时间段文本先校验 */
    if (cfg_copy.range_mode == (uint32_t)EXU_RANGE_CUSTOM) {
        int64_t cs = 0;
        int64_t ce = 0;

        if ((exu_parse_dt(&cfg_copy.start_text[0], &cs) == 0u) ||
            (exu_parse_dt(&cfg_copy.end_text[0], &ce) == 0u)) {
            jb_log(L"[错误] 指定时间段格式无效, 应为 yyyy-MM-dd HH:mm:ss");
            return -1;
        }
        if (cs > ce) {
            jb_log(L"[错误] 指定时间段起始晚于结束");
            return -1;
        }
    }

    (void)exu_make_export_name(&cfg_copy.serial[0], exu_now(), &now_name[0], 96u);
    jb_join(&stage[0], EXU_PATH_MAX, &cfg_copy.out_dir[0], &now_name[0]);
    jb_mkdirs(&stage[0]);
    (void)lstrcpynW(p_result, &stage[0], (int)cap);
    jb_log(L"[信息] 输出目录: %s", &stage[0]);
    jb_log(L"[信息] 设备: %s", &cfg_copy.serial[0]);

    sh = adbp_sh_open(&cfg_copy.adb[0], &cfg_copy.serial[0], &cfg_copy.user[0],
                      &cfg_copy.pwd[0], 0u);
    if (sh == NULL) {
        jb_log(L"[错误] 设备shell登录失败(检查adb路径/账号密码/设备状态)");
        return -1;
    }
    jb_log(L"[信息] shell登录成功");

    now_dev = jb_device_now(sh);
    if (now_dev == 0) {
        now_dev = exu_now();
        jb_log(L"[警告] 设备时间获取失败, 使用本机时间");
    }
    {
        int64_t cs = 0;
        int64_t ce = 0;

        (void)exu_parse_dt(&cfg_copy.start_text[0], &cs);
        (void)exu_parse_dt(&cfg_copy.end_text[0], &ce);
        exu_compute_range((EXU_RANGE_E)cfg_copy.range_mode, now_dev, cs, ce,
                          &range_start, &range_end);
    }
    if (cfg_copy.range_mode == (uint32_t)EXU_RANGE_ALL) {
        jb_log(L"[信息] 时间范围: 全部");
    } else {
        wchar_t s1[32];
        wchar_t s2[32];

        exu_format_dt(range_start, &s1[0], 32u);
        exu_format_dt(range_end, &s2[0], 32u);
        jb_log(L"[信息] 时间范围: %s ~ %s", &s1[0], &s2[0]);
    }

    exu_build_target(&cfg_copy.src[0], &cfg_copy.proc[0], &main_target[0], EXU_PATH_MAX);
    jb_log(L"[信息] 导出目标: %s", &main_target[0]);
    extra_count = exu_split_paths(&cfg_copy.extra[0], &extras[0], EXU_EXTRA_MAX);

    if (cfg_copy.range_mode == (uint32_t)EXU_RANGE_ALL) {
        /* 全部: 整体拉取 */
        (void)jb_pull_whole(&cfg_copy, sh, &main_target[0], &stage[0], L"日志目录");
    } else {
        /* 时间段: 设备侧列出 mtime, 过滤后逐文件导出 */
        char target_u8[EXU_PATH_MAX];
        char cmd[JB_CMD_MAX];
        static char list_out[4u * 1024u * 1024u];
        uint32_t list_len = 0u;
        uint8_t listed = 0u;

        p_files = (EXU_FILE_T *)HeapAlloc(GetProcessHeap(), 0u,
                                          (SIZE_T)EXU_FILE_MAX * sizeof(EXU_FILE_T));
        if (p_files == NULL) {
            jb_log(L"[错误] 内存不足(文件清单)");
            adbp_sh_close(sh);
            return -1;
        }
        (void)jb_w2u8(&main_target[0], &target_u8[0], EXU_PATH_MAX);
        (void)wsprintfA(&cmd[0],
                        "find \"%s\" -type f 2>/dev/null | xargs -r stat -c '%%Y|%%n' 2>/dev/null",
                        &target_u8[0]);
        if (adbp_sh_run(sh, &cmd[0], &list_out[0], (uint32_t)sizeof(list_out),
                        &list_len, JB_LIST_TIMEOUT_MS) == 0) {
            file_count = exu_parse_stat_list(&list_out[0], list_len, p_files,
                                             EXU_FILE_MAX);
            listed = 1u;
            jb_log(L"[信息] 设备文件总数: %u", (unsigned int)file_count);
        }
        if (listed == 0u) {
            jb_log(L"[警告] 设备文件清单失败, 回退为整体拉取(不做时间过滤)");
            (void)jb_pull_whole(&cfg_copy, sh, &main_target[0], &stage[0], L"日志目录");
        } else {
            /* 选中范围 + 逐文件拉取(保持相对目录结构) */
            for (i = 0u; i < file_count; i++) {
                if ((p_files[i].mtime >= range_start) &&
                    (p_files[i].mtime <= range_end)) {
                    sel_count++;
                }
            }
            jb_log(L"[信息] 命中时间范围文件: %u", (unsigned int)sel_count);
            {
                uint32_t done = 0u;
                uint32_t target_len = (uint32_t)lstrlenA(&target_u8[0]);

                for (i = 0u; (i < file_count) && (ret == 0); i++) {
                    wchar_t dev_w[EXU_PATH_MAX];
                    wchar_t rel_w[EXU_PATH_MAX];
                    wchar_t dest_dir[EXU_PATH_MAX];
                    const char *p_dev = &p_files[i].path[0];
                    wchar_t err[ADBP_ERR_MAX];
                    uint32_t plen = 0u;
                    uint32_t k = 0u;

                    if ((p_files[i].mtime < range_start) ||
                        (p_files[i].mtime > range_end)) {
                        continue;
                    }
                    if (jb_cancelled() != 0u) {
                        ret = -2;
                        break;
                    }
                    plen = (uint32_t)strlen(p_dev);
                    (void)MultiByteToWideChar(CP_UTF8, 0u, p_dev, (int32_t)plen,
                                              &dev_w[0], EXU_PATH_MAX - 1);
                    /* 相对路径 = 去掉 main_target 前缀 */
                    if ((plen > target_len) &&
                        (memcmp(p_dev, &target_u8[0], target_len) == 0) &&
                        (p_dev[target_len] == '/')) {
                        (void)MultiByteToWideChar(CP_UTF8, 0u, &p_dev[target_len],
                                                  (int32_t)(plen - target_len),
                                                  &rel_w[0], EXU_PATH_MAX - 1);
                    } else {
                        lstrcpynW(&rel_w[0], jb_basename(&dev_w[0]), EXU_PATH_MAX);
                    }
                    /* 去掉文件名, 只留子目录 */
                    {
                        wchar_t *p_slash = NULL;
                        uint32_t rl = (uint32_t)lstrlenW(&rel_w[0]);

                        for (k = 0u; k < rl; k++) {
                            if (rel_w[k] == L'/') {
                                p_slash = &rel_w[k];
                            }
                        }
                        if (p_slash != NULL) {
                            *p_slash = L'\0';
                        } else {
                            rel_w[0] = L'\0';
                        }
                    }
                    /* 归入以目标目录名命名的子目录: <stage>\<proc>\<rel> */
                    {
                        wchar_t base_dir[EXU_PATH_MAX];

                        jb_join(&base_dir[0], EXU_PATH_MAX, &stage[0],
                                jb_basename(&main_target[0]));
                        jb_join(&dest_dir[0], EXU_PATH_MAX, &base_dir[0],
                                (rel_w[0] != L'\0') ? &rel_w[0] : NULL);
                    }
                    jb_mkdirs(&dest_dir[0]);
                    jb_log(L"[信息] 导出文件: %s", &dev_w[0]);
                    {
                        uint32_t attempt = 0u;
                        uint8_t pulled = 0u;

                        /* 日志轮转期间偶发"成功但未落盘": 校验本地文件并重试 */
                        for (attempt = 0u; (attempt < 2u) && (pulled == 0u); attempt++) {
                            wchar_t local_file[EXU_PATH_MAX];

                            jb_join(&local_file[0], EXU_PATH_MAX, &dest_dir[0],
                                    jb_basename(&dev_w[0]));
                            if ((adbp_pull(&cfg_copy.adb[0], &cfg_copy.serial[0],
                                           &dev_w[0], &dest_dir[0], &err[0],
                                           ADBP_ERR_MAX) == 0) &&
                                (GetFileAttributesW(&local_file[0]) != INVALID_FILE_ATTRIBUTES)) {
                                pulled = 1u;
                            } else if (attempt == 0u) {
                                Sleep(300u);
                            }
                        }
                        if (pulled == 0u) {
                            jb_log(L"[警告] 拉取失败: %s (%s)", &dev_w[0], &err[0]);
                        }
                    }
                    done++;
                    if (pfn_prog != NULL) {
                        pfn_prog(done, sel_count, p_user);
                    }
                    if (((done % 20u) == 0u) && (done < sel_count)) {
                        jb_log(L"[信息] 进度: %u/%u", (unsigned int)done,
                               (unsigned int)sel_count);
                    }
                }
                jb_log(L"[信息] 已导出文件: %u/%u", (unsigned int)done,
                       (unsigned int)sel_count);
            }
            if (ret == -2) {
                jb_log(L"[信息] 用户停止导出");
            }
        }
        (void)HeapFree(GetProcessHeap(), 0u, p_files);
        p_files = NULL;
    }

    /* 额外文件路径: 始终整体导出 */
    for (i = 0u; (i < extra_count) && (ret == 0); i++) {
        if (jb_cancelled() != 0u) {
            ret = -2;
            jb_log(L"[信息] 用户停止导出");
            break;
        }
        (void)jb_pull_whole(&cfg_copy, sh, &extras[i][0], &stage[0], L"额外路径");
    }

    adbp_sh_close(sh);
    sh = NULL;

    if (ret == 0) {
        jb_log(L"[信息] 导出完成");
    }

    /* 压缩(用户取消也压缩已有部分, 便于保留) */
    if ((cfg_copy.zip != 0u) && (GetFileAttributesW(&stage[0]) != INVALID_FILE_ATTRIBUTES)) {
        uint32_t name_len = (uint32_t)lstrlenW(&now_name[0]);

        (void)lstrcpynW(&zip_path[0], &now_name[0], EXU_PATH_MAX);
        zip_path[name_len] = L'\0';
        (void)lstrcatW(&zip_path[0], L".zip");
        {
            wchar_t full_zip[EXU_PATH_MAX];

            jb_join(&full_zip[0], EXU_PATH_MAX, &cfg_copy.out_dir[0], &zip_path[0]);
            jb_log(L"[信息] 压缩中: %s", &full_zip[0]);
            if (jb_make_zip(&stage[0], &full_zip[0]) == 0) {
                jb_log(L"[信息] 压缩完成: %s", &full_zip[0]);
                (void)lstrcpynW(p_result, &full_zip[0], (int)cap);
                export_job_delete_tree(&stage[0]);
                jb_log(L"[信息] 已删除未压缩暂存目录");
            } else {
                jb_log(L"[警告] 压缩失败, 保留未压缩目录: %s", &stage[0]);
            }
        }
    }

    return ret;
}
