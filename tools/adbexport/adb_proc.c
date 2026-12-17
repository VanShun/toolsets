/**
 * @file    adb_proc.c
 * @author  herongshun
 * @date    2026-12-17
 * @brief   ADB 进程与会话封装实现
 *          shell 会话: 管道子进程 + 读线程 + 提示驱动登录(OpenWrt login/
 *          Password), 命令以"行首结束标记"收口; 关闭时先发 exit 再兜底杀进程
 */

#include <windows.h>
#include <process.h>
#include <stdint.h>
#include <string.h>
#include "adb_proc.h"

/* -------------------------------------------------------------------------- */
/*  宏定义                                                                     */
/* -------------------------------------------------------------------------- */
#define ADBP_CHUNK          4096u            /**< 单次读块 */
#define ADBP_SH_BUF_MAX     (8u * 1024u * 1024u) /**< 会话输出缓冲容量 */
#define ADBP_POLL_MS        20u              /**< 等待轮询步进 */
#define ADBP_LOGIN_WAIT_MS  4500u            /**< 等"login:"提示超时 */
#define ADBP_PWD_WAIT_DEF   8000u            /**< 等"assword"提示缺省超时 */
#define ADBP_READY_MARK     "__ADBEXP_READY__"   /**< 就绪标记 */
#define ADBP_END_MARK       "__ADBEXP_END__"     /**< 命令结束标记 */

/* -------------------------------------------------------------------------- */
/*  内部类型                                                                    */
/* -------------------------------------------------------------------------- */

/** 会话实体 */
struct ADBP_SH_TAG
{
    PROCESS_INFORMATION pi;      /**< 子进程 */
    HANDLE     stdin_wr;         /**< 写端(向shell输入) */
    HANDLE     stdout_rd;        /**< 读端(shell输出) */
    HANDLE     h_thread;         /**< 读线程 */
    volatile uint32_t stop;      /**< 读线程退出标志 */
    CRITICAL_SECTION cs;         /**< 缓冲保护 */
    char      *p_buf;            /**< 输出缓冲 */
    uint32_t   used;             /**< 已写长度 */
    uint8_t    overflow;         /**< 缓冲溢出标志 */
};

/* -------------------------------------------------------------------------- */
/*  内部私有函数: 通用                                                         */
/* -------------------------------------------------------------------------- */

/**
 * @brief   文件是否存在
 * @param   p_path 路径
 * @return  1: 存在; 0: 否
 */
static uint8_t adbp_file_exists(const wchar_t *p_path)
{
    DWORD attr = GetFileAttributesW(p_path);

    return ((attr != INVALID_FILE_ATTRIBUTES) &&
            ((attr & FILE_ATTRIBUTE_DIRECTORY) == 0u)) ? 1u : 0u;
}

/**
 * @brief   取 exe 所在目录(不含尾部反斜杠)
 * @param   p_out 输出
 * @param   cap   容量
 * @return  无
 */
static void adbp_exe_dir(wchar_t *p_out, uint32_t cap)
{
    uint32_t i = 0u;
    int32_t last = -1;

    p_out[0] = L'\0';
    (void)GetModuleFileNameW(NULL, p_out, (DWORD)cap);
    for (i = 0u; (p_out[i] != L'\0') && (i < cap); i++) {
        if (p_out[i] == L'\\') {
            last = (int32_t)i;
        }
    }
    if (last >= 0) {
        p_out[last] = L'\0';
    }
}

/**
 * @brief   宽字符串转UTF-8
 * @param   p_text 宽字符
 * @param   p_out  输出(字节)
 * @param   cap    容量
 * @return  写入字节数(0=失败)
 */
static uint32_t adbp_w2u8(const wchar_t *p_text, char *p_out, uint32_t cap)
{
    int32_t n = WideCharToMultiByte(CP_UTF8, 0u, p_text, -1, p_out, (int32_t)cap,
                                    NULL, NULL);

    return (n > 0) ? (uint32_t)(n - 1) : 0u;
}

/**
 * @brief   在字节区中查找ASCII子串
 * @param   p_hay  [in] 数据
 * @param   len    [in] 长度
 * @param   p_needle [in] 子串(ASCII)
 * @return  首次出现偏移; -1=无
 */
static int32_t adbp_memfind(const char *p_hay, uint32_t len, const char *p_needle)
{
    uint32_t nlen = (uint32_t)lstrlenA(p_needle);
    uint32_t i = 0u;

    if ((nlen == 0u) || (nlen > len)) {
        return -1;
    }
    for (i = 0u; (i + nlen) <= len; i++) {
        if (memcmp(&p_hay[i], p_needle, (size_t)nlen) == 0) {
            return (int32_t)i;
        }
    }

    return -1;
}

/* -------------------------------------------------------------------------- */
/*  内部私有函数: adb 查找                                                     */
/* -------------------------------------------------------------------------- */

/**
 * @brief   候选路径检查
 * @param   p_path 候选
 * @param   p_out  输出
 * @param   cap    容量
 * @return  1: 命中; 0: 否
 */
static uint8_t adbp_try_path(const wchar_t *p_path, wchar_t *p_out, uint32_t cap)
{
    if ((p_path == NULL) || (p_path[0] == L'\0')) {
        return 0u;
    }
    if (adbp_file_exists(p_path) == 0u) {
        return 0u;
    }
    (void)lstrcpynW(p_out, p_path, (int)cap);

    return 1u;
}

uint8_t adbp_find_adb(const wchar_t *p_hint, wchar_t *p_out, uint32_t cap)
{
    wchar_t exe_dir[ADBP_PATH_MAX];
    wchar_t path[ADBP_PATH_MAX];
    wchar_t env[ADBP_PATH_MAX];
    DWORD env_len = 0u;

    if ((p_out == NULL) || (cap < 8u)) {
        return 0u;
    }
    p_out[0] = L'\0';

    /* 1) 配置提示路径 */
    if (adbp_try_path(p_hint, p_out, cap) != 0u) {
        return 1u;
    }

    adbp_exe_dir(&exe_dir[0], ADBP_PATH_MAX);

    /* 2) exe 同目录 / platform-tools 子目录 */
    (void)wsprintfW(&path[0], L"%s\\adb.exe", &exe_dir[0]);
    if (adbp_try_path(&path[0], p_out, cap) != 0u) {
        return 1u;
    }
    (void)wsprintfW(&path[0], L"%s\\platform-tools\\adb.exe", &exe_dir[0]);
    if (adbp_try_path(&path[0], p_out, cap) != 0u) {
        return 1u;
    }

    /* 3) PATH */
    {
        wchar_t found[ADBP_PATH_MAX];

        if ((SearchPathW(NULL, L"adb.exe", NULL, ADBP_PATH_MAX, &found[0], NULL) > 0u) &&
            (adbp_try_path(&found[0], p_out, cap) != 0u)) {
            return 1u;
        }
    }

    /* 4) ANDROID_HOME / ANDROID_SDK_ROOT */
    env_len = GetEnvironmentVariableW(L"ANDROID_HOME", &env[0], ADBP_PATH_MAX);
    if ((env_len > 0u) && (env_len < ADBP_PATH_MAX)) {
        (void)wsprintfW(&path[0], L"%s\\platform-tools\\adb.exe", &env[0]);
        if (adbp_try_path(&path[0], p_out, cap) != 0u) {
            return 1u;
        }
    }
    env_len = GetEnvironmentVariableW(L"ANDROID_SDK_ROOT", &env[0], ADBP_PATH_MAX);
    if ((env_len > 0u) && (env_len < ADBP_PATH_MAX)) {
        (void)wsprintfW(&path[0], L"%s\\platform-tools\\adb.exe", &env[0]);
        if (adbp_try_path(&path[0], p_out, cap) != 0u) {
            return 1u;
        }
    }

    /* 5) %LOCALAPPDATA%\Android\Sdk\platform-tools */
    env_len = GetEnvironmentVariableW(L"LOCALAPPDATA", &env[0], ADBP_PATH_MAX);
    if ((env_len > 0u) && (env_len < ADBP_PATH_MAX)) {
        (void)wsprintfW(&path[0], L"%s\\Android\\Sdk\\platform-tools\\adb.exe", &env[0]);
        if (adbp_try_path(&path[0], p_out, cap) != 0u) {
            return 1u;
        }
    }

    return 0u;
}

/* -------------------------------------------------------------------------- */
/*  内部私有函数: 一次性命令执行                                               */
/* -------------------------------------------------------------------------- */

int32_t adbp_run(const wchar_t *p_cmdline, uint32_t timeout_ms,
                 char *p_out, uint32_t out_cap, uint32_t *p_out_len)
{
    SECURITY_ATTRIBUTES sa;
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    HANDLE h_rd = NULL;
    HANDLE h_wr = NULL;
    wchar_t cmdline[2048];
    DWORD start_tick = 0u;
    DWORD exit_code = 0u;
    uint32_t pos = 0u;
    uint8_t done = 0u;
    uint8_t timed_out = 0u;
    int32_t ret = -1;

    if ((p_cmdline == NULL) || (p_out == NULL) || (p_out_len == NULL)) {
        return -1;
    }
    p_out[0] = '\0';
    *p_out_len = 0u;
    memset(&sa, 0, sizeof(sa));
    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    sa.nLength = (DWORD)sizeof(sa);
    sa.bInheritHandle = TRUE;

    if (CreatePipe(&h_rd, &h_wr, &sa, 0) == 0) {
        return -1;
    }
    (void)SetHandleInformation(h_rd, HANDLE_FLAG_INHERIT, 0u);
    si.cb = (DWORD)sizeof(si);
    si.dwFlags = (DWORD)STARTF_USESTDHANDLES;
    si.hStdOutput = h_wr;
    si.hStdError = h_wr;    /* stderr并流, 便于统一报错 */
    si.hStdInput = NULL;
    (void)lstrcpynW(&cmdline[0], p_cmdline, 2048);

    if (CreateProcessW(NULL, &cmdline[0], NULL, NULL, TRUE,
                       (DWORD)CREATE_NO_WINDOW, NULL, NULL, &si, &pi) == 0) {
        (void)CloseHandle(h_rd);
        (void)CloseHandle(h_wr);
        return -1;
    }
    (void)CloseHandle(pi.hThread);
    (void)CloseHandle(h_wr);
    h_wr = NULL;
    start_tick = GetTickCount();

    while (done == 0u) {
        DWORD avail = 0u;
        DWORD got = 0u;
        uint8_t alive = 0u;

        if (PeekNamedPipe(h_rd, NULL, 0u, NULL, &avail, NULL) != 0) {
            while ((avail > 0u) && (pos < out_cap)) {
                DWORD want = avail;
                char tmp[ADBP_CHUNK];

                if (want > ADBP_CHUNK) {
                    want = ADBP_CHUNK;
                }
                if (ReadFile(h_rd, &tmp[0], want, &got, NULL) == 0) {
                    break;
                }
                if (got > (out_cap - pos)) {
                    got = (out_cap - pos);
                }
                memcpy(&p_out[pos], &tmp[0], (size_t)got);
                pos += got;
                avail = (avail > got) ? (avail - got) : 0u;
            }
        }
        if (WaitForSingleObject(pi.hProcess, 0u) == WAIT_OBJECT_0) {
            /* 进程结束: 再取干净剩余数据 */
            DWORD avail2 = 0u;

            while ((PeekNamedPipe(h_rd, NULL, 0u, NULL, &avail2, NULL) != 0) &&
                   (avail2 > 0u) && (pos < out_cap)) {
                char tmp[ADBP_CHUNK];
                DWORD want = (avail2 > ADBP_CHUNK) ? ADBP_CHUNK : avail2;

                if (ReadFile(h_rd, &tmp[0], want, &got, NULL) == 0) {
                    break;
                }
                if (got > (out_cap - pos)) {
                    got = (out_cap - pos);
                }
                memcpy(&p_out[pos], &tmp[0], (size_t)got);
                pos += got;
            }
            done = 1u;
            alive = 0u;
        } else {
            alive = 1u;
        }
        (void)alive;
        if ((done == 0u) && (timeout_ms > 0u) &&
            ((GetTickCount() - start_tick) > timeout_ms)) {
            (void)TerminateProcess(pi.hProcess, (UINT)1);
            (void)WaitForSingleObject(pi.hProcess, 2000u);
            done = 1u;
            timed_out = 1u;
        }
        if (done == 0u) {
            Sleep(ADBP_POLL_MS);
        }
    }
    if ((timed_out == 0u) && (GetExitCodeProcess(pi.hProcess, &exit_code) != 0)) {
        ret = (int32_t)exit_code;
    }
    (void)CloseHandle(pi.hProcess);
    (void)CloseHandle(h_rd);
    p_out[pos] = '\0';
    *p_out_len = pos;

    return ret;
}

int32_t adbp_list_devices(const wchar_t *p_adb, ADBP_DEV_T *p_devs, uint32_t cap,
                          uint32_t *p_count, wchar_t *p_err, uint32_t err_cap)
{
    wchar_t cmd[1024];
    char *p_out = NULL;
    uint32_t out_len = 0u;
    int32_t rc = 0;

    if ((p_devs == NULL) || (p_count == NULL)) {
        return -1;
    }
    *p_count = 0u;
    if (p_err != NULL) {
        p_err[0] = L'\0';
    }
    p_out = (char *)HeapAlloc(GetProcessHeap(), 0u, 256u * 1024u);
    if (p_out == NULL) {
        return -1;
    }
    (void)wsprintfW(&cmd[0], L"\"%s\" devices -l", p_adb);
    rc = adbp_run(&cmd[0], 30000u, p_out, 256u * 1024u, &out_len);
    if (rc != 0) {
        if (p_err != NULL) {
            (void)lstrcpynW(p_err, L"adb devices 执行失败(检查 adb 路径)", (int)err_cap);
        }
        (void)HeapFree(GetProcessHeap(), 0u, p_out);
        return -1;
    }

    /* 逐行解析: "序列号  状态 [附加描述]" */
    {
        uint32_t i = 0u;
        uint32_t line_start = 0u;

        for (i = 0u; i <= out_len; i++) {
            if ((i == out_len) || (p_out[i] == '\n')) {
                uint32_t llen = i - line_start;
                uint32_t c = line_start;
                uint32_t f0 = 0u;
                uint32_t f1 = 0u;
                uint32_t f2 = 0u;

                if ((llen > 0u) && (p_out[line_start + llen - 1u] == '\r')) {
                    llen--;
                }
                /* 跳过表头/空行 */
                if ((llen > 0u) &&
                    (memcmp(&p_out[line_start], "List of devices", 15u) != 0) &&
                    (memcmp(&p_out[line_start], "* daemon", 8u) != 0) &&
                    (*p_count < cap)) {
                    uint32_t k = 0u;

                    /* 取三个空白分隔字段 */
                    while ((c < (line_start + llen)) && (p_out[c] == ' ')) {
                        c++;
                    }
                    f0 = c;
                    while ((c < (line_start + llen)) && (p_out[c] != ' ')) {
                        c++;
                    }
                    f1 = c;
                    while ((c < (line_start + llen)) && (p_out[c] == ' ')) {
                        c++;
                    }
                    f2 = c;
                    while ((c < (line_start + llen)) && (p_out[c] != ' ')) {
                        c++;
                    }
                    if ((f1 > f0) && (f2 > f1)) {
                        ADBP_DEV_T *p_dev = &p_devs[*p_count];
                        uint32_t n = 0u;

                        memset(p_dev, 0, sizeof(ADBP_DEV_T));
                        n = f1 - f0;
                        if (n >= ADBP_SERIAL_MAX) {
                            n = ADBP_SERIAL_MAX - 1u;
                        }
                        for (k = 0u; k < n; k++) {
                            p_dev->serial[k] = (wchar_t)p_out[f0 + k];
                        }
                        n = c - f2;
                        if (n >= ADBP_STATE_MAX) {
                            n = ADBP_STATE_MAX - 1u;
                        }
                        for (k = 0u; k < n; k++) {
                            p_dev->state[k] = (wchar_t)p_out[f2 + k];
                        }
                        /* 附加描述(状态后剩余, UTF-8解码以兼容中文型号) */
                        {
                            uint32_t d0 = c;
                            uint32_t dn = 0u;
                            int32_t wlen = 0;

                            while ((d0 < (line_start + llen)) && (p_out[d0] == ' ')) {
                                d0++;
                            }
                            dn = (line_start + llen) - d0;
                            if (dn >= ADBP_DESC_MAX) {
                                dn = ADBP_DESC_MAX - 1u;
                            }
                            wlen = MultiByteToWideChar(CP_UTF8, 0u, &p_out[d0],
                                                       (int32_t)dn, &p_dev->desc[0],
                                                       (int32_t)ADBP_DESC_MAX);
                            if (wlen <= 0) {
                                for (k = 0u; k < dn; k++) {
                                    p_dev->desc[k] = (wchar_t)(uint8_t)p_out[d0 + k];
                                }
                            }
                        }
                        (*p_count)++;
                    }
                }
                line_start = i + 1u;
            }
        }
    }
    (void)HeapFree(GetProcessHeap(), 0u, p_out);

    return 0;
}

int32_t adbp_pull(const wchar_t *p_adb, const wchar_t *p_serial,
                  const wchar_t *p_dev, const wchar_t *p_local,
                  wchar_t *p_err, uint32_t err_cap)
{
    wchar_t cmd[2048];
    char *p_out = NULL;
    uint32_t out_len = 0u;
    int32_t rc = 0;
    uint8_t ok = 0u;

    if (p_err != NULL) {
        p_err[0] = L'\0';
    }
    if ((p_serial != NULL) && (p_serial[0] != L'\0')) {
        (void)wsprintfW(&cmd[0], L"\"%s\" -s %s pull \"%s\" \"%s\"",
                        p_adb, p_serial, p_dev, p_local);
    } else {
        (void)wsprintfW(&cmd[0], L"\"%s\" pull \"%s\" \"%s\"",
                        p_adb, p_dev, p_local);
    }
    p_out = (char *)HeapAlloc(GetProcessHeap(), 0u, 64u * 1024u);
    if (p_out == NULL) {
        return -1;
    }
    rc = adbp_run(&cmd[0], 0u, p_out, 64u * 1024u, &out_len);   /* 0=不限时 */
    if (rc == 0) {
        ok = 1u;
    } else if (adbp_memfind(p_out, out_len, "pulled") >= 0) {
        ok = 1u;   /* 部分版本无失败仍返回非0: 以输出为准 */
    }
    if (ok == 0u) {
        /* 取输出末段作为错误提示 */
        if (p_err != NULL) {
            uint32_t n = (out_len < 200u) ? out_len : 200u;
            uint32_t k = 0u;

            for (k = 0u; (k < n) && (k < (err_cap - 1u)); k++) {
                char ch = p_out[(out_len - n) + k];

                if ((ch == '\r') || (ch == '\n')) {
                    ch = ' ';
                }
                p_err[k] = (wchar_t)((uint8_t)ch < 0x80u ? ch : '?');
            }
            p_err[k] = L'\0';
            if (p_err[0] == L'\0') {
                (void)lstrcpynW(p_err, L"adb pull 失败", (int)err_cap);
            }
        }
        (void)HeapFree(GetProcessHeap(), 0u, p_out);
        return -1;
    }
    (void)HeapFree(GetProcessHeap(), 0u, p_out);

    return 0;
}

/* -------------------------------------------------------------------------- */
/*  内部私有函数: shell 会话                                                   */
/* -------------------------------------------------------------------------- */

/**
 * @brief   会话读线程: 阻塞读并追加到缓冲(溢出置标志)
 * @param   p_arg 会话
 * @return  0
 */
static uint32_t __stdcall adbp_sh_reader(void *p_arg)
{
    ADBP_SH h = (ADBP_SH)p_arg;
    char tmp[ADBP_CHUNK];

    while (h->stop == 0u) {
        DWORD got = 0u;

        if (ReadFile(h->stdout_rd, &tmp[0], (DWORD)ADBP_CHUNK, &got, NULL) == 0) {
            break;
        }
        if (got == 0u) {
            break;
        }
        EnterCriticalSection(&h->cs);
        if ((h->used + got) <= ADBP_SH_BUF_MAX) {
            memcpy(&h->p_buf[h->used], &tmp[0], (size_t)got);
            h->used += got;
        } else {
            h->overflow = 1u;
        }
        LeaveCriticalSection(&h->cs);
    }

    return 0u;
}

/**
 * @brief   会话写入(自动补LF)
 * @param   h     会话
 * @param   p_ascii 文本(ASCII/UTF-8, 不含换行)
 * @return  0: 成功; -1: 失败
 */
static int32_t adbp_sh_write(ADBP_SH h, const char *p_ascii)
{
    DWORD written = 0u;
    char line[1200];
    uint32_t n = (uint32_t)lstrlenA(p_ascii);

    if (n > (uint32_t)(sizeof(line) - 3u)) {
        n = (uint32_t)(sizeof(line) - 3u);
    }
    memcpy(&line[0], p_ascii, (size_t)n);
    line[n] = '\n';
    n++;
    if (WriteFile(h->stdin_wr, &line[0], n, &written, NULL) == 0) {
        return -1;
    }

    return 0;
}

/**
 * @brief   查找"标记后紧跟数字"的出现位置
 *          设备shell输出形如 "<提示符> __ADBEXP_END__0"(提示符与输出同行),
 *          故不能按行首匹配; 输入回显行中标记后为'$'/换行, 借此排除
 * @param   p_buf  缓冲
 * @param   from   起始
 * @param   used   有效长度
 * @param   p_mark 标记
 * @return  命中偏移; -1=无
 */
static int32_t adbp_find_mark_digit(const char *p_buf, uint32_t from,
                                    uint32_t used, const char *p_mark)
{
    uint32_t mlen = (uint32_t)lstrlenA(p_mark);
    uint32_t i = 0u;

    if (mlen == 0u) {
        return -1;
    }
    for (i = from; (i + mlen) < used; i++) {
        if ((memcmp(&p_buf[i], p_mark, (size_t)mlen) == 0) &&
            (p_buf[i + mlen] >= '0') && (p_buf[i + mlen] <= '9')) {
            return (int32_t)i;
        }
    }

    return -1;
}

/**
 * @brief   等待普通子串出现(登录提示等)
 * @param   h       会话
 * @param   p_needle 子串
 * @param   from    起始扫描偏移
 * @param   timeout_ms 超时
 * @param   p_found [out] 命中偏移
 * @return  1: 命中; 0: 超时
 */
static uint8_t adbp_sh_wait_sub(ADBP_SH h, const char *p_needle, uint32_t from,
                                uint32_t timeout_ms, uint32_t *p_found)
{
    DWORD start = GetTickCount();
    int32_t hit = -1;

    for (;;) {
        EnterCriticalSection(&h->cs);
        if (h->used > from) {
            hit = adbp_memfind(&h->p_buf[from], h->used - from, p_needle);
            if (hit >= 0) {
                hit += (int32_t)from;
            }
        }
        LeaveCriticalSection(&h->cs);
        if (hit >= 0) {
            if (p_found != NULL) {
                *p_found = (uint32_t)hit;
            }
            return 1u;
        }
        if ((GetTickCount() - start) > timeout_ms) {
            return 0u;
        }
        Sleep(ADBP_POLL_MS);
    }
}

/**
 * @brief   等待"标记+数字"出现
 * @param   h       会话
 * @param   p_mark  标记
 * @param   from    起始扫描偏移
 * @param   timeout_ms 超时
 * @param   p_found [out] 命中偏移
 * @return  1: 命中; 0: 超时
 */
static uint8_t adbp_sh_wait(ADBP_SH h, const char *p_mark, uint32_t from,
                            uint32_t timeout_ms, uint32_t *p_found)
{
    DWORD start = GetTickCount();
    int32_t hit = -1;

    for (;;) {
        EnterCriticalSection(&h->cs);
        hit = adbp_find_mark_digit(h->p_buf, from, h->used, p_mark);
        LeaveCriticalSection(&h->cs);
        if (hit >= 0) {
            if (p_found != NULL) {
                *p_found = (uint32_t)hit;
            }
            return 1u;
        }
        if ((GetTickCount() - start) > timeout_ms) {
            return 0u;
        }
        Sleep(ADBP_POLL_MS);
    }
}

static ADBP_SH adbp_sh_try_open(const wchar_t *p_adb, const wchar_t *p_serial,
                          const wchar_t *p_user, const wchar_t *p_pwd,
                          uint32_t pwd_wait_ms)
{
    ADBP_SH h = NULL;
    SECURITY_ATTRIBUTES sa;
    STARTUPINFOW si;
    HANDLE in_rd = NULL;
    HANDLE out_wr = NULL;
    wchar_t cmdline[1024];
    uint32_t found = 0u;
    uint8_t ok = 0u;

    if (pwd_wait_ms == 0u) {
        pwd_wait_ms = ADBP_PWD_WAIT_DEF;
    }
    h = (ADBP_SH)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(struct ADBP_SH_TAG));
    if (h == NULL) {
        return NULL;
    }
    h->p_buf = (char *)HeapAlloc(GetProcessHeap(), 0u, ADBP_SH_BUF_MAX);
    if (h->p_buf == NULL) {
        (void)HeapFree(GetProcessHeap(), 0u, h);
        return NULL;
    }
    InitializeCriticalSection(&h->cs);
    memset(&sa, 0, sizeof(sa));
    memset(&si, 0, sizeof(si));
    sa.nLength = (DWORD)sizeof(sa);
    sa.bInheritHandle = TRUE;

    do {
        if (CreatePipe(&h->stdout_rd, &out_wr, &sa, 0) == 0) {
            break;
        }
        if (CreatePipe(&in_rd, &h->stdin_wr, &sa, 0) == 0) {
            break;
        }
        (void)SetHandleInformation(h->stdout_rd, HANDLE_FLAG_INHERIT, 0u);
        (void)SetHandleInformation(h->stdin_wr, HANDLE_FLAG_INHERIT, 0u);
        si.cb = (DWORD)sizeof(si);
        si.dwFlags = (DWORD)STARTF_USESTDHANDLES;
        si.hStdInput = in_rd;
        si.hStdOutput = out_wr;
        si.hStdError = out_wr;
        if ((p_serial != NULL) && (p_serial[0] != L'\0')) {
            (void)wsprintfW(&cmdline[0], L"\"%s\" -s %s shell", p_adb, p_serial);
        } else {
            (void)wsprintfW(&cmdline[0], L"\"%s\" shell", p_adb);
        }
        if (CreateProcessW(NULL, &cmdline[0], NULL, NULL, TRUE,
                           (DWORD)CREATE_NO_WINDOW, NULL, NULL, &si, &h->pi) == 0) {
            break;
        }
        (void)CloseHandle(h->pi.hThread);
        (void)CloseHandle(in_rd);
        in_rd = NULL;
        (void)CloseHandle(out_wr);
        out_wr = NULL;
        h->h_thread = (HANDLE)_beginthreadex(NULL, 0u, &adbp_sh_reader, h, 0u, NULL);
        if (h->h_thread == NULL) {
            break;
        }

        /* 登录序列: 提示驱动 + 超时兜底(无提示设备直接进入就绪探测) */
        if ((p_user != NULL) && (p_user[0] != L'\0')) {
            char user_u8[128];
            char pwd_u8[128];

            (void)adbp_w2u8(p_user, &user_u8[0], 128u);
            (void)adbp_w2u8(p_pwd, &pwd_u8[0], 128u);
            if (adbp_sh_wait_sub(h, "ogin:", 0u, ADBP_LOGIN_WAIT_MS, &found) != 0u) {
                (void)adbp_sh_write(h, &user_u8[0]);
                if (adbp_sh_wait_sub(h, "assword", 0u, pwd_wait_ms, &found) != 0u) {
                    (void)adbp_sh_write(h, &pwd_u8[0]);
                }
                Sleep(900u);   /* 登录成功横幅输出 */
            }
        }
        /* 关回显(有stty则生效), 就绪标记确认shell可交互 */
        (void)adbp_sh_write(h, "stty -echo 2>/dev/null");
        Sleep(150u);
        {
            uint32_t mark_pos = 0u;
            char ready[64];

            (void)wsprintfA(&ready[0], "echo %s0", ADBP_READY_MARK);
            (void)adbp_sh_write(h, &ready[0]);
            if (adbp_sh_wait(h, ADBP_READY_MARK, 0u, 6000u, &mark_pos) != 0u) {
                ok = 1u;
            }
        }
    } while (0);

    if (in_rd != NULL) {
        (void)CloseHandle(in_rd);
    }
    if (out_wr != NULL) {
        (void)CloseHandle(out_wr);
    }
    if (ok == 0u) {
#ifdef ADBP_DEBUG
        {
            HANDLE hf = CreateFileA("adbp_dbg.txt", GENERIC_WRITE, 0u, NULL,
                                    CREATE_ALWAYS, 0u, NULL);
            DWORD w = 0u;

            if (hf != INVALID_HANDLE_VALUE) {
                EnterCriticalSection(&h->cs);
                (void)WriteFile(hf, h->p_buf, h->used, &w, NULL);
                LeaveCriticalSection(&h->cs);
                (void)CloseHandle(hf);
            }
        }
#endif
        adbp_sh_close(h);
        return NULL;
    }

    return h;
}

ADBP_SH adbp_sh_open(const wchar_t *p_adb, const wchar_t *p_serial,
                     const wchar_t *p_user, const wchar_t *p_pwd,
                     uint32_t pwd_wait_ms)
{
    ADBP_SH h = adbp_sh_try_open(p_adb, p_serial, p_user, p_pwd, pwd_wait_ms);

    if (h == NULL) {
        /* 设备登录槽偶发未释放/提示时序抖动: 稍候重试一次 */
        Sleep(1200u);
        h = adbp_sh_try_open(p_adb, p_serial, p_user, p_pwd, pwd_wait_ms);
    }

    return h;
}

int32_t adbp_sh_run(ADBP_SH h, const char *p_cmd,
                    char *p_out, uint32_t out_cap, uint32_t *p_out_len,
                    uint32_t timeout_ms)
{
    uint32_t pos0 = 0u;
    uint32_t mark_pos = 0u;
    char end_line[64];
    uint32_t end_pos = 0u;
    uint32_t dst = 0u;
    uint32_t seg = 0u;

    if ((h == NULL) || (p_cmd == NULL) || (p_out == NULL) || (p_out_len == NULL)) {
        return -1;
    }
    p_out[0] = '\0';
    *p_out_len = 0u;

    EnterCriticalSection(&h->cs);
    pos0 = h->used;
    LeaveCriticalSection(&h->cs);

    if (adbp_sh_write(h, p_cmd) != 0) {
        return -1;
    }
    (void)wsprintfA(&end_line[0], "echo %s$?", ADBP_END_MARK);
    if (adbp_sh_write(h, &end_line[0]) != 0) {
        return -1;
    }

    /* 结束标记: 设备shell提示符与输出同行, 以"标记+数字"识别 */
    if (adbp_sh_wait(h, ADBP_END_MARK, pos0, timeout_ms, &mark_pos) == 0u) {
#ifdef ADBP_DEBUG
        {
            HANDLE hf = CreateFileA("adbp_cmd_dbg.txt", GENERIC_WRITE, 0u, NULL,
                                    CREATE_ALWAYS, 0u, NULL);
            DWORD w = 0u;

            if (hf != INVALID_HANDLE_VALUE) {
                EnterCriticalSection(&h->cs);
                (void)WriteFile(hf, h->p_buf, h->used, &w, NULL);
                LeaveCriticalSection(&h->cs);
                (void)CloseHandle(hf);
            }
        }
#endif
        return -1;
    }

    EnterCriticalSection(&h->cs);
    if ((mark_pos >= h->used) || (mark_pos < pos0)) {
        LeaveCriticalSection(&h->cs);
        return -1;
    }

    /* 段尾: 丢弃结束标记行前的提示符(标记行以"提示符"开头, 位于上一行换行后) */
    end_pos = mark_pos;
    {
        uint32_t i = mark_pos;

        while (i > pos0) {
            if (h->p_buf[i - 1u] == '\n') {
                end_pos = i - 1u;
                if ((end_pos > pos0) && (h->p_buf[end_pos - 1u] == '\r')) {
                    end_pos--;
                }
                break;
            }
            i--;
        }
    }

    /* 段首: 首行形如 "提示符<输出...>", 剥离到 "# " / "$ " 之后 */
    {
        uint32_t i = pos0;
        uint32_t limit = end_pos;
        uint32_t n = 0u;

        while ((i + 1u) < limit) {
            if (((h->p_buf[i] == '#') || (h->p_buf[i] == '$')) &&
                (h->p_buf[i + 1u] == ' ')) {
                pos0 = i + 2u;
                break;
            }
            if (h->p_buf[i] == '\n') {
                break;
            }
            i++;
            n++;
            if (n > 256u) {
                break;   /* 非提示符形态: 保留原文 */
            }
        }
    }
    seg = (end_pos > pos0) ? (end_pos - pos0) : 0u;

    /* 拷贝 + CRLF归一 + 压缩连续空行 + 去尾空白 */
    {
        uint32_t i = 0u;

        for (i = pos0; (i < end_pos) && (dst < out_cap); i++) {
            char ch = h->p_buf[i];

            if (ch == '\r') {
                continue;
            }
            if (ch == '\n') {
                if ((dst > 0u) && (p_out[dst - 1u] == '\n')) {
                    continue;
                }
            }
            p_out[dst] = ch;
            dst++;
        }
        while ((dst > 0u) && ((p_out[dst - 1u] == '\n') || (p_out[dst - 1u] == ' '))) {
            dst--;
        }
    }
    (void)seg;
    (void)end_line;
    LeaveCriticalSection(&h->cs);
    p_out[dst] = '\0';
    *p_out_len = dst;

    return 0;
}

void adbp_sh_close(ADBP_SH h)
{
    DWORD exit_code = 0u;

    if (h == NULL) {
        return;
    }
    if (h->h_thread != NULL) {
        (void)adbp_sh_write(h, "exit");
        (void)WaitForSingleObject(h->pi.hProcess, 800u);
    }
    if (GetExitCodeProcess(h->pi.hProcess, &exit_code) != 0) {
        if (exit_code == STILL_ACTIVE) {
            (void)TerminateProcess(h->pi.hProcess, (UINT)1);
            (void)WaitForSingleObject(h->pi.hProcess, 1500u);
        }
    }
    h->stop = 1u;
    if (h->stdin_wr != NULL) {
        (void)CloseHandle(h->stdin_wr);
        h->stdin_wr = NULL;
    }
    if (h->h_thread != NULL) {
        (void)WaitForSingleObject(h->h_thread, 2000u);
        (void)CloseHandle(h->h_thread);
        h->h_thread = NULL;
    }
    if (h->stdout_rd != NULL) {
        (void)CloseHandle(h->stdout_rd);
        h->stdout_rd = NULL;
    }
    (void)CloseHandle(h->pi.hProcess);
    DeleteCriticalSection(&h->cs);
    if (h->p_buf != NULL) {
        (void)HeapFree(GetProcessHeap(), 0u, h->p_buf);
    }
    (void)HeapFree(GetProcessHeap(), 0u, h);
}
