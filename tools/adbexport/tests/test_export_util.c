/**
 * @file    test_export_util.c
 * @author  herongshun
 * @date    2026-12-17
 * @brief   export_util 模块单元测试(控制台)
 *          覆盖: 文件清单解析(正常/脏行)、时间解析与格式化往返、
 *          时间范围计算、导出目标拼接(全部/gps_app/.exe/绝对路径)、
 *          额外路径拆分、导出目录名清洗
 */

#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <windows.h>
#include "export_util.h"

/* -------------------------------------------------------------------------- */
/*  宏定义                                                                     */
/* -------------------------------------------------------------------------- */
#define TEST_PASS  0
#define TEST_FAIL  1

/**
 * @brief   宽字符串查找(替代可能缺失声明的wcsstr)
 * @param   p_hay    被查文本
 * @param   p_needle 子串
 * @return  命中指针; NULL=无
 */
static const wchar_t *w_find(const wchar_t *p_hay, const wchar_t *p_needle)
{
    uint32_t nlen = (uint32_t)lstrlenW(p_needle);
    uint32_t i = 0u;

    if (nlen == 0u) {
        return p_hay;
    }
    for (i = 0u; p_hay[i] != L'\0'; i++) {
        uint32_t k = 0u;

        for (k = 0u; k < nlen; k++) {
            if (p_hay[i + k] != p_needle[k]) {
                break;
            }
        }
        if (k == nlen) {
            return &p_hay[i];
        }
    }

    return NULL;
}

/* -------------------------------------------------------------------------- */
/*  内部私有函数                                                               */
/* -------------------------------------------------------------------------- */

/**
 * @brief   宽串比较断言
 * @param   p_got  实际
 * @param   p_want 期望
 * @param   p_name 用例名
 * @return  0: 通过; 1: 失败
 */
static int32_t expect_wstr(const wchar_t *p_got, const wchar_t *p_want, const char *p_name)
{
    if (lstrcmpW(p_got, p_want) != 0) {
        printf("[FAIL] %s: got '%ls' want '%ls'\n", p_name, p_got, p_want);
        return TEST_FAIL;
    }

    return TEST_PASS;
}

/**
 * @brief   用例: 文件清单解析
 * @return  0: 通过; 1: 失败
 */
static int32_t test_parse_list(void)
{
    const char *text =
        "1797506177|/mnt/sdisk/yx_log/app.log.1\r\n"
        "garbage line\r\n"
        "1797504519|/mnt/sdisk/yx_log/gps_app.exe/gps_app.exe_20261130.log\r\n"
        "\r\n"
        "123|/x\r\n";
    EXU_FILE_T files[8];
    uint32_t n = 0u;

    memset(&files[0], 0, sizeof(files));
    n = exu_parse_stat_list(text, (uint32_t)strlen(text), &files[0], 8u);
    if (n != 3u) {
        printf("[FAIL] test_parse_list: count=%u\n", (unsigned int)n);
        return TEST_FAIL;
    }
    if ((files[0].mtime != 1797506177LL) ||
        (strcmp(&files[0].path[0], "/mnt/sdisk/yx_log/app.log.1") != 0)) {
        printf("[FAIL] test_parse_list: entry0\n");
        return TEST_FAIL;
    }
    if (strcmp(&files[2].path[0], "/x") != 0) {
        printf("[FAIL] test_parse_list: entry2\n");
        return TEST_FAIL;
    }

    return TEST_PASS;
}

/**
 * @brief   用例: 时间解析/格式化往返
 * @return  0: 通过; 1: 失败
 */
static int32_t test_datetime(void)
{
    int64_t epoch = 0;
    wchar_t text[32];

    if (exu_parse_dt(L"2026-12-17 19:49:26", &epoch) == 0u) {
        printf("[FAIL] test_datetime: parse failed\n");
        return TEST_FAIL;
    }
    exu_format_dt(epoch, &text[0], 32u);
    if (expect_wstr(&text[0], L"2026-12-17 19:49:26", "test_datetime") != TEST_PASS) {
        return TEST_FAIL;
    }
    if (exu_parse_dt(L"bad", &epoch) != 0u) {
        printf("[FAIL] test_datetime: bad text accepted\n");
        return TEST_FAIL;
    }
    if (exu_parse_dt(L"2026/12/17 08:05:09", &epoch) == 0u) {
        printf("[FAIL] test_datetime: slash format rejected\n");
        return TEST_FAIL;
    }

    return TEST_PASS;
}

/**
 * @brief   用例: 时间范围计算
 * @return  0: 通过; 1: 失败
 */
static int32_t test_range(void)
{
    int64_t now = 1797508166LL;
    int64_t s = 0;
    int64_t e = 0;

    exu_compute_range(EXU_RANGE_LAST10M, now, 0, 0, &s, &e);
    if ((s != now - 600) || (e != now)) {
        printf("[FAIL] test_range: 10m\n");
        return TEST_FAIL;
    }
    exu_compute_range(EXU_RANGE_LAST1H, now, 0, 0, &s, &e);
    if ((s != now - 3600) || (e != now)) {
        printf("[FAIL] test_range: 1h\n");
        return TEST_FAIL;
    }
    exu_compute_range(EXU_RANGE_ALL, now, 0, 0, &s, &e);
    if (s != 0) {
        printf("[FAIL] test_range: all\n");
        return TEST_FAIL;
    }
    exu_compute_range(EXU_RANGE_CUSTOM, now, 100, 200, &s, &e);
    if ((s != 100) || (e != 200)) {
        printf("[FAIL] test_range: custom\n");
        return TEST_FAIL;
    }
    if (exu_today_start() <= 0) {
        printf("[FAIL] test_range: today start\n");
        return TEST_FAIL;
    }

    return TEST_PASS;
}

/**
 * @brief   用例: 导出目标拼接
 * @return  0: 通过; 1: 失败
 */
static int32_t test_target(void)
{
    wchar_t out[EXU_PATH_MAX];

    exu_build_target(L"/mnt/sdisk/yx_log", L"全部", &out[0], EXU_PATH_MAX);
    if (expect_wstr(&out[0], L"/mnt/sdisk/yx_log", "target:all") != TEST_PASS) {
        return TEST_FAIL;
    }
    exu_build_target(L"/mnt/sdisk/yx_log/", L"gps_app", &out[0], EXU_PATH_MAX);
    if (expect_wstr(&out[0], L"/mnt/sdisk/yx_log/gps_app.exe", "target:app") != TEST_PASS) {
        return TEST_FAIL;
    }
    exu_build_target(L"/mnt/sdisk/yx_log", L"gps_app.exe", &out[0], EXU_PATH_MAX);
    if (expect_wstr(&out[0], L"/mnt/sdisk/yx_log/gps_app.exe", "target:exe") != TEST_PASS) {
        return TEST_FAIL;
    }
    exu_build_target(L"/mnt/sdisk/yx_log", L"/data/foo", &out[0], EXU_PATH_MAX);
    if (expect_wstr(&out[0], L"/data/foo", "target:abs") != TEST_PASS) {
        return TEST_FAIL;
    }

    return TEST_PASS;
}

/**
 * @brief   用例: 额外路径拆分与目录名清洗
 * @return  0: 通过; 1: 失败
 */
static int32_t test_split_and_name(void)
{
    wchar_t paths[EXU_EXTRA_MAX][EXU_PATH_MAX];
    wchar_t name[96];
    uint32_t n = 0u;

    memset(&paths[0], 0, sizeof(paths));
    n = exu_split_paths(L" /a/b ; /c/d,, /e/f \n", &paths[0], EXU_EXTRA_MAX);
    if (n != 3u) {
        printf("[FAIL] test_split: count=%u\n", (unsigned int)n);
        return TEST_FAIL;
    }
    if (expect_wstr(&paths[0][0], L"/a/b", "split:0") != TEST_PASS) {
        return TEST_FAIL;
    }
    if (expect_wstr(&paths[2][0], L"/e/f", "split:2") != TEST_PASS) {
        return TEST_FAIL;
    }
    exu_make_export_name(L"MPY25DO1J0118750P", 1797508166LL, &name[0], 96u);
    if (w_find(&name[0], L"adb_export_MPY25DO1J0118750P_") == NULL) {
        printf("[FAIL] test_split: export name '%ls'\n", &name[0]);
        return TEST_FAIL;
    }
    exu_make_export_name(L"a b/c*d", 1797508166LL, &name[0], 96u);
    if (w_find(&name[0], L"adb_export_abcd_") == NULL) {
        printf("[FAIL] test_split: sanitize '%ls'\n", &name[0]);
        return TEST_FAIL;
    }

    return TEST_PASS;
}

/* -------------------------------------------------------------------------- */
/*  外部函数                                                                   */
/* -------------------------------------------------------------------------- */

/**
 * @brief   测试入口
 * @return  0: 全部通过; 1: 存在失败
 */
int main(void)
{
    int32_t failed = 0;

    failed += test_parse_list();
    failed += test_datetime();
    failed += test_range();
    failed += test_target();
    failed += test_split_and_name();
    if (failed == 0) {
        printf("[PASS] all export_util tests passed\n");
        return 0;
    }
    printf("[FAIL] %d export_util test(s) failed\n", failed);

    return 1;
}
