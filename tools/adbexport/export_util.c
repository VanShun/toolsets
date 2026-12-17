/**
 * @file    export_util.c
 * @author  herongshun
 * @date    2026-12-17
 * @brief   日志导出纯逻辑实现
 */

#include <windows.h>
#include <stdint.h>
#include <string.h>
#include "export_util.h"

/* -------------------------------------------------------------------------- */
/*  宏定义                                                                     */
/* -------------------------------------------------------------------------- */
#define EXU_SEC_PER_DAY     86400

/* -------------------------------------------------------------------------- */
/*  内部私有函数                                                               */
/* -------------------------------------------------------------------------- */

/**
 * @brief   解析十进制整数(带符号)
 * @param   p     [in]  起始
 * @param   p_end [out] 结束位置(可为NULL)
 * @return  数值; 无数字返回0
 */
static int64_t exu_atoi64(const char *p, const char **p_end)
{
    int64_t v = 0;
    int32_t sign = 1;
    uint8_t any = 0u;

    if (*p == '-') {
        sign = -1;
        p++;
    }
    while ((*p >= '0') && (*p <= '9')) {
        v = (v * 10) + (int64_t)(*p - '0');
        p++;
        any = 1u;
    }
    if (p_end != NULL) {
        *p_end = p;
    }

    return (any != 0u) ? (v * sign) : 0;
}

/**
 * @brief   系统时间(SystemTime) -> 本地epoch秒
 * @param   p_st 时间
 * @return  epoch
 */
static int64_t exu_st_to_epoch(const SYSTEMTIME *p_st)
{
    FILETIME ft;
    FILETIME ft_local;
    ULARGE_INTEGER u;

    if (SystemTimeToFileTime(p_st, &ft) == 0) {
        return 0;
    }
    if (LocalFileTimeToFileTime(&ft, &ft_local) == 0) {
        ft_local = ft;
    }
    u.LowPart = ft_local.dwLowDateTime;
    u.HighPart = ft_local.dwHighDateTime;

    return (int64_t)((u.QuadPart / 10000000ULL) - 11644473600ULL);
}

/**
 * @brief   epoch秒 -> 本地系统时间
 * @param   epoch 秒
 * @param   p_st  [out] 时间
 * @return  无
 */
static void exu_epoch_to_st(int64_t epoch, SYSTEMTIME *p_st)
{
    ULARGE_INTEGER u;
    FILETIME ft;
    FILETIME ft_local;

    u.QuadPart = (uint64_t)(epoch + 11644473600LL) * 10000000ULL;
    ft.dwLowDateTime = u.LowPart;
    ft.dwHighDateTime = u.HighPart;
    if (FileTimeToLocalFileTime(&ft, &ft_local) == 0) {
        ft_local = ft;
    }
    (void)FileTimeToSystemTime(&ft_local, p_st);
}

/* -------------------------------------------------------------------------- */
/*  外部函数                                                                   */
/* -------------------------------------------------------------------------- */

uint32_t exu_parse_stat_list(const char *p_text, uint32_t text_len,
                             EXU_FILE_T *p_files, uint32_t cap)
{
    uint32_t count = 0u;
    uint32_t i = 0u;
    uint32_t ls = 0u;

    if ((p_text == NULL) || (p_files == NULL)) {
        return 0u;
    }
    for (i = 0u; (i <= text_len) && (count < cap); i++) {
        if ((i == text_len) || (p_text[i] == '\n')) {
            uint32_t le = i;
            uint32_t bar = 0u;
            uint32_t k = 0u;
            uint8_t has_bar = 0u;

            if ((le > ls) && (p_text[le - 1u] == '\r')) {
                le--;
            }
            /* 形如 "1797506177|/mnt/sdisk/yx_log/app.log.1" */
            for (k = ls; k < le; k++) {
                if (p_text[k] == '|') {
                    bar = k;
                    has_bar = 1u;
                    break;
                }
            }
            if ((has_bar != 0u) && (bar > ls) && ((bar + 1u) < le) &&
                (p_text[ls] >= '0') && (p_text[ls] <= '9')) {
                const char *p_end = NULL;
                int64_t mt = exu_atoi64(&p_text[ls], &p_end);
                uint32_t plen = le - (bar + 1u);

                if ((p_end == &p_text[bar]) || (p_end != NULL)) {
                    EXU_FILE_T *p_file = &p_files[count];

                    memset(p_file, 0, sizeof(EXU_FILE_T));
                    p_file->mtime = mt;
                    if (plen >= EXU_PATH_MAX) {
                        plen = EXU_PATH_MAX - 1u;
                    }
                    memcpy(&p_file->path[0], &p_text[bar + 1u], (size_t)plen);
                    count++;
                }
            }
            ls = i + 1u;
        }
    }

    return count;
}

void exu_format_dt(int64_t epoch, wchar_t *p_out, uint32_t cap)
{
    SYSTEMTIME st;

    memset(&st, 0, sizeof(st));
    exu_epoch_to_st(epoch, &st);
    (void)wsprintfW(p_out, L"%04u-%02u-%02u %02u:%02u:%02u",
                    (unsigned int)st.wYear, (unsigned int)st.wMonth,
                    (unsigned int)st.wDay, (unsigned int)st.wHour,
                    (unsigned int)st.wMinute, (unsigned int)st.wSecond);
    (void)cap;
}

uint8_t exu_parse_dt(const wchar_t *p_text, int64_t *p_epoch)
{
    SYSTEMTIME st;
    uint32_t nums[6] = {0u, 0u, 0u, 0u, 0u, 0u};
    uint32_t idx = 0u;
    uint32_t acc = 0u;
    uint32_t digits = 0u;
    uint32_t i = 0u;

    if ((p_text == NULL) || (p_epoch == NULL)) {
        return 0u;
    }
    for (i = 0u; (p_text[i] != L'\0') && (idx < 6u); i++) {
        wchar_t ch = p_text[i];

        if ((ch >= L'0') && (ch <= L'9')) {
            acc = (acc * 10u) + (uint32_t)(ch - L'0');
            digits++;
        } else if (digits > 0u) {
            nums[idx] = acc;
            idx++;
            acc = 0u;
            digits = 0u;
        } else {
            /* 分隔符 */
        }
    }
    if ((digits > 0u) && (idx < 6u)) {
        nums[idx] = acc;
        idx++;
    }
    if (idx < 6u) {
        return 0u;   /* 六个数字段: 年 月 日 时 分 秒 */
    }
    memset(&st, 0, sizeof(st));
    st.wYear = (WORD)nums[0];
    st.wMonth = (WORD)nums[1];
    st.wDay = (WORD)nums[2];
    st.wHour = (WORD)nums[3];
    st.wMinute = (WORD)nums[4];
    st.wSecond = (WORD)nums[5];
    if ((st.wYear < 1970u) || (st.wMonth < 1u) || (st.wMonth > 12u) ||
        (st.wDay < 1u) || (st.wDay > 31u) || (st.wHour > 23u) ||
        (st.wMinute > 59u) || (st.wSecond > 59u)) {
        return 0u;
    }
    *p_epoch = exu_st_to_epoch(&st);

    return 1u;
}

int64_t exu_now(void)
{
    FILETIME ft;
    ULARGE_INTEGER u;

    GetSystemTimeAsFileTime(&ft);
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;

    return (int64_t)((u.QuadPart / 10000000ULL) - 11644473600ULL);
}

int64_t exu_today_start(void)
{
    SYSTEMTIME st;
    FILETIME ft;
    FILETIME ft_local;
    ULARGE_INTEGER u;

    GetLocalTime(&st);
    st.wHour = 0u;
    st.wMinute = 0u;
    st.wSecond = 0u;
    st.wMilliseconds = 0u;
    if (SystemTimeToFileTime(&st, &ft) == 0) {
        return exu_now();
    }
    if (LocalFileTimeToFileTime(&ft, &ft_local) == 0) {
        ft_local = ft;
    }
    u.LowPart = ft_local.dwLowDateTime;
    u.HighPart = ft_local.dwHighDateTime;

    return (int64_t)((u.QuadPart / 10000000ULL) - 11644473600ULL);
}

void exu_compute_range(EXU_RANGE_E mode, int64_t now, int64_t custom_start,
                       int64_t custom_end, int64_t *p_start, int64_t *p_end)
{
    int64_t start = 0;
    int64_t end = now;

    switch (mode)
    {
        case EXU_RANGE_LAST10M:
        {
            start = now - 600;
            break;
        }
        case EXU_RANGE_LAST1H:
        {
            start = now - 3600;
            break;
        }
        case EXU_RANGE_TODAY:
        {
            start = exu_today_start();
            break;
        }
        case EXU_RANGE_ALL:
        {
            start = 0;
            break;
        }
        case EXU_RANGE_CUSTOM:
        {
            start = custom_start;
            end = custom_end;
            break;
        }
        default:
        {
            start = now - 3600;
            break;
        }
    }
    if (p_start != NULL) {
        *p_start = start;
    }
    if (p_end != NULL) {
        *p_end = end;
    }
}

void exu_build_target(const wchar_t *p_src, const wchar_t *p_proc,
                      wchar_t *p_out, uint32_t cap)
{
    uint32_t i = 0u;

    if ((p_out == NULL) || (cap < 8u)) {
        return;
    }
    p_out[0] = L'\0';
    if (p_src == NULL) {
        return;
    }
    lstrcpynW(p_out, p_src, (int)cap);
    while ((p_out[i] != L'\0') && (i < cap)) {
        i++;
    }
    while ((i > 0u) && (p_out[i - 1u] == L'/')) {
        p_out[i - 1u] = L'\0';
        i--;
    }
    if ((p_proc == NULL) || (p_proc[0] == L'\0') ||
        (lstrcmpW(p_proc, L"全部") == 0) || (lstrcmpiW(p_proc, L"ALL") == 0) ||
        (lstrcmpW(p_proc, L"*") == 0)) {
        return;
    }
    /* 绝对路径: 直接覆盖 */
    if (p_proc[0] == L'/') {
        lstrcpynW(p_out, p_proc, (int)cap);
        return;
    }
    (void)lstrcatW(p_out, L"/");
    (void)lstrcatW(p_out, p_proc);
    {
        uint32_t len = (uint32_t)lstrlenW(p_out);

        if ((len < 4u) || (lstrcmpiW(&p_out[len - 4u], L".exe") != 0)) {
            (void)lstrcatW(p_out, L".exe");
        }
    }
}

uint32_t exu_split_paths(const wchar_t *p_text,
                         wchar_t p_paths[][EXU_PATH_MAX], uint32_t max)
{
    uint32_t count = 0u;
    uint32_t i = 0u;

    if ((p_text == NULL) || (p_paths == NULL)) {
        return 0u;
    }
    while ((p_text[i] != L'\0') && (count < max)) {
        wchar_t buf[EXU_PATH_MAX];
        uint32_t n = 0u;

        while ((p_text[i] == L' ') || (p_text[i] == L'\t') ||
               (p_text[i] == L';') || (p_text[i] == L',') ||
               (p_text[i] == L'\r') || (p_text[i] == L'\n')) {
            i++;
        }
        while ((p_text[i] != L'\0') && (p_text[i] != L';') &&
               (p_text[i] != L',') && (p_text[i] != L'\r') &&
               (p_text[i] != L'\n') && (n < (EXU_PATH_MAX - 1u))) {
            buf[n] = p_text[i];
            n++;
            i++;
        }
        while ((n > 0u) && (buf[n - 1u] == L' ')) {
            n--;
        }
        if (n > 0u) {
            buf[n] = L'\0';
            lstrcpynW(&p_paths[count][0], &buf[0], (int)EXU_PATH_MAX);
            count++;
        }
    }

    return count;
}

void exu_make_export_name(const wchar_t *p_serial, int64_t now,
                          wchar_t *p_out, uint32_t cap)
{
    SYSTEMTIME st;
    wchar_t clean[64];
    uint32_t n = 0u;
    uint32_t i = 0u;

    memset(&st, 0, sizeof(st));
    memset(&clean[0], 0, sizeof(clean));
    exu_epoch_to_st(now, &st);
    if (p_serial != NULL) {
        for (i = 0u; (p_serial[i] != L'\0') && (n < 48u); i++) {
            wchar_t ch = p_serial[i];

            if (((ch >= L'A') && (ch <= L'Z')) || ((ch >= L'a') && (ch <= L'z')) ||
                ((ch >= L'0') && (ch <= L'9')) || (ch == L'-') || (ch == L'_')) {
                clean[n] = ch;
                n++;
            }
        }
    }
    if (n == 0u) {
        lstrcpynW(&clean[0], L"device", 64);
    }
    (void)wsprintfW(p_out, L"adb_export_%s_%04u%02u%02u_%02u%02u%02u",
                    &clean[0], (unsigned int)st.wYear, (unsigned int)st.wMonth,
                    (unsigned int)st.wDay, (unsigned int)st.wHour,
                    (unsigned int)st.wMinute, (unsigned int)st.wSecond);
    (void)cap;
}
