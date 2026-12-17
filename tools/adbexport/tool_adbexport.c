/**
 * @file    tool_adbexport.c
 * @author  herongshun
 * @date    2026-12-17
 * @brief   ADB 日志/文件导出工具界面实现(单窗体)
 *          布局: 设备[序列号+刷新] / 时间范围[5模式+指定时间段]
 *                / 导出源[日志路径+进程+额外路径] / ADB登录[账号/密码/adb路径]
 *                / 输出[目录+压缩+导出日志+打开目录] / [开始导出|停止|打开目录]
 *                + 日志区;
 *          导出在后台线程执行, 日志/进度经WM_APP消息回投界面线程
 */

#include <windows.h>
#include <process.h>
#include <commctrl.h>
#include <shlobj.h>
#include <shellapi.h>
#include <stdint.h>
#include <string.h>
#include "ui_common.h"
#include "adb_proc.h"
#include "export_util.h"
#include "export_job.h"
#include "tool_adbexport.h"

/* -------------------------------------------------------------------------- */
/*  宏定义: 控件ID                                                             */
/* -------------------------------------------------------------------------- */
#define AEX_IDC_CB_DEV        8001u  /**< 设备下拉 */
#define AEX_IDC_BTN_REFRESH   8002u  /**< 刷新设备 */
#define AEX_IDC_ST_DEVS       8003u  /**< 设备计数 */
#define AEX_IDC_RD_10M        8010u  /**< 最近10分钟 */
#define AEX_IDC_RD_1H         8011u  /**< 最近1小时 */
#define AEX_IDC_RD_TODAY      8012u  /**< 今天 */
#define AEX_IDC_RD_ALL        8013u  /**< 全部 */
#define AEX_IDC_RD_CUSTOM     8014u  /**< 指定时间段 */
#define AEX_IDC_ED_START      8015u  /**< 起始时间 */
#define AEX_IDC_ED_END        8016u  /**< 结束时间 */
#define AEX_IDC_ED_SRC        8020u  /**< 日志路径 */
#define AEX_IDC_CB_PROC       8021u  /**< 进程/子目录 */
#define AEX_IDC_ED_EXTRA      8022u  /**< 额外文件路径 */
#define AEX_IDC_ED_OUT        8023u  /**< 输出目录 */
#define AEX_IDC_CK_ZIP        8024u  /**< 压缩为zip */
#define AEX_IDC_CK_LOG        8025u  /**< 保存导出日志 */
#define AEX_IDC_CK_OPEN       8026u  /**< 完成后打开目录 */
#define AEX_IDC_ED_USER       8030u  /**< 登录账号 */
#define AEX_IDC_ED_PWD        8031u  /**< 登录密码 */
#define AEX_IDC_ED_ADB        8032u  /**< adb 路径 */
#define AEX_IDC_BTN_ADB      8040u  /**< 浏览adb */
#define AEX_IDC_BTN_OUT      8041u  /**< 浏览输出目录 */
#define AEX_IDC_BTN_REPROC   8042u  /**< 刷新进程候选 */
#define AEX_IDC_ST_TITLE_BASE 8080u /**< 分区标题基址 */
#define AEX_IDC_BTN_START    8050u  /**< 开始导出 */
#define AEX_IDC_BTN_STOP     8051u  /**< 停止 */
#define AEX_IDC_BTN_OPENOUT  8052u  /**< 打开输出目录 */
#define AEX_IDC_ST_STATUS    8053u  /**< 状态文本 */
#define AEX_IDC_ED_LOG       8060u  /**< 日志区 */

/* 静态标签ID(仅用于排布) */
#define AEX_IDC_ST_LABEL_BASE 8070u

/* -------------------------------------------------------------------------- */
/*  宏定义: 布局                                                               */
/* -------------------------------------------------------------------------- */
#define AEX_CLASS_NAME    L"TS_ADBEXPORT_WND"   /**< 窗口类名 */
#define AEX_WND_TITLE     L"ADB 日志导出工具"    /**< 窗口标题 */
#define AEX_WND_W         860u                  /**< 初始宽 */
#define AEX_WND_H         720u                  /**< 初始高 */
#define AEX_MIN_W         760u                  /**< 最小宽 */
#define AEX_MIN_H         560u                  /**< 最小高 */
#define AEX_MARGIN        12u                   /**< 边距 */
#define AEX_ROW_H         26u                   /**< 行高 */
#define AEX_LABEL_W       96u                   /**< 标签宽 */
#define AEX_GAP           8u                    /**< 控件间距 */
#define AEX_GROUP_H       34u                   /**< 分组标题高 */

#define AEX_MSG_LOG       (WM_APP + 10u)        /**< 日志行(堆指针) */
#define AEX_MSG_PROG      (WM_APP + 11u)        /**< 进度(done,total) */
#define AEX_MSG_DONE      (WM_APP + 12u)        /**< 完成(rc, 堆路径) */
#define AEX_MSG_PROCS     (WM_APP + 13u)        /**< 进程候选(堆宽串, 换行分隔) */

/* -------------------------------------------------------------------------- */
/*  内部类型                                                                    */
/* -------------------------------------------------------------------------- */

/** 工作线程上下文 */
typedef struct AEX_CTX_TAG
{
    HWND             hwnd;      /**< 主窗口 */
    EXPORT_CFG_T     cfg;       /**< 导出配置(值拷贝) */
    volatile LONG    cancel;    /**< 取消标志 */
    HANDLE           h_thread;  /**< 工作线程 */
} AEX_CTX_T;

/* -------------------------------------------------------------------------- */
/*  模块内部全局变量                                                           */
/* -------------------------------------------------------------------------- */

static uint8_t   g_aex_class_ready = 0u;   /**< 窗口类注册标志 */
static HINSTANCE g_aex_instance = NULL;    /**< 实例句柄 */
static HWND      g_aex_hwnd = NULL;        /**< 主窗口 */
static AEX_CTX_T g_aex_ctx;                /**< 工作上下文 */
static uint8_t   g_aex_running = 0u;       /**< 导出进行中 */
static wchar_t   g_aex_result[EXU_PATH_MAX]; /**< 最近结果路径 */
static uint8_t   g_aex_standalone = 0u;    /**< 独立运行标志 */
static wchar_t   g_aex_ini[EXU_PATH_MAX];  /**< ini 路径 */
static uint32_t  g_aex_dev_count = 0u;     /**< 设备数 */

static void aex_refresh_procs(HWND hwnd);   /**< 进程候选异步刷新 */

/* -------------------------------------------------------------------------- */
/*  内部私有函数: ini                                                          */
/* -------------------------------------------------------------------------- */

/**
 * @brief   初始化ini路径(exe同目录 adbexport.ini)
 * @return  无
 */
static void aex_ini_init(void)
{
    wchar_t exe[EXU_PATH_MAX];
    uint32_t i = 0u;
    int32_t last = -1;

    (void)GetModuleFileNameW(NULL, &exe[0], EXU_PATH_MAX);
    for (i = 0u; (exe[i] != L'\0') && (i < EXU_PATH_MAX); i++) {
        if (exe[i] == L'\\') {
            last = (int32_t)i;
        }
    }
    if (last >= 0) {
        exe[last] = L'\0';
    }
    (void)wsprintfW(&g_aex_ini[0], L"%s\\adbexport.ini", &exe[0]);
    (void)exe;
}

/**
 * @brief   读取ini字符串
 * @param   p_key 键
 * @param   p_def 缺省
 * @param   p_out 输出
 * @param   cap   容量
 * @return  无
 */
static void aex_ini_get(const wchar_t *p_key, const wchar_t *p_def,
                        wchar_t *p_out, uint32_t cap)
{
    (void)GetPrivateProfileStringW(L"Export", p_key, p_def, p_out, cap, &g_aex_ini[0]);
}

/**
 * @brief   写ini字符串
 * @param   p_key 键
 * @param   p_val 值
 * @return  无
 */
static void aex_ini_set(const wchar_t *p_key, const wchar_t *p_val)
{
    (void)WritePrivateProfileStringW(L"Export", p_key, p_val, &g_aex_ini[0]);
}

/**
 * @brief   读ini整数
 * @param   p_key 键
 * @param   def   缺省
 * @return  值
 */
static uint32_t aex_ini_get_uint(const wchar_t *p_key, uint32_t def)
{
    return (uint32_t)GetPrivateProfileIntW(L"Export", p_key, (INT)def, &g_aex_ini[0]);
}

/* -------------------------------------------------------------------------- */
/*  内部私有函数: 控件辅助                                                     */
/* -------------------------------------------------------------------------- */

/**
 * @brief   创建子控件
 * @param   hwnd   父窗口
 * @param   p_cls  类名
 * @param   p_text 文本
 * @param   style  样式
 * @param   id     控件ID
 * @param   font   字体种类
 * @return  控件句柄
 */
static HWND aex_child(HWND hwnd, const wchar_t *p_cls, const wchar_t *p_text,
                      uint32_t style, uint32_t id, uint32_t font)
{
    HWND h = CreateWindowExW(0u, p_cls, p_text, (WS_CHILD | WS_VISIBLE | style),
                             0, 0, 10, 10, hwnd, (HMENU)(uintptr_t)id,
                             g_aex_instance, NULL);

    if (h != NULL) {
        ui_common_apply_font_kind(h, font);
    }

    return h;
}

/**
 * @brief   宽串前缀比较
 * @param   p_text   文本
 * @param   p_prefix 前缀
 * @return  1: 前缀匹配
 */
static uint8_t aex_wprefix(const wchar_t *p_text, const wchar_t *p_prefix)
{
    uint32_t i = 0u;

    for (i = 0u; p_prefix[i] != L'\0'; i++) {
        if (p_text[i] != p_prefix[i]) {
            return 0u;
        }
    }

    return 1u;
}

/**
 * @brief   读取控件文本(截断保护)
 * @param   hwnd 主窗口
 * @param   id   控件ID
 * @param   p_out 输出
 * @param   cap  容量
 * @return  无
 */
static void aex_text(HWND hwnd, uint32_t id, wchar_t *p_out, uint32_t cap)
{
    memset(p_out, 0, (SIZE_T)cap * sizeof(wchar_t));
    (void)SendMessageW(GetDlgItem(hwnd, (int)id), WM_GETTEXT, (WPARAM)cap,
                       (LPARAM)p_out);
}

/**
 * @brief   设置控件文本
 * @param   hwnd 主窗口
 * @param   id   控件ID
 * @param   p_text 文本
 * @return  无
 */
static void aex_set(HWND hwnd, uint32_t id, const wchar_t *p_text)
{
    SetWindowTextW(GetDlgItem(hwnd, (int)id), p_text);
}

/**
 * @brief   追加日志行(日志框只读, 临时解锁追加)
 * @param   hwnd 主窗口
 * @param   p_text 文本(可含换行)
 * @return  无
 */
static void aex_log_append(HWND hwnd, const wchar_t *p_text)
{
    HWND h_ed = GetDlgItem(hwnd, (int)AEX_IDC_ED_LOG);
    uint32_t len = 0u;

    if (h_ed == NULL) {
        return;
    }
    len = (uint32_t)SendMessageW(h_ed, WM_GETTEXTLENGTH, 0u, 0u);
    (void)SendMessageW(h_ed, EM_SETREADONLY, (WPARAM)FALSE, (LPARAM)0);
    (void)SendMessageW(h_ed, EM_SETSEL, (WPARAM)len, (LPARAM)len);
    (void)SendMessageW(h_ed, EM_REPLACESEL, (WPARAM)FALSE, (LPARAM)p_text);
    (void)SendMessageW(h_ed, EM_REPLACESEL, (WPARAM)FALSE, (LPARAM)L"\r\n");
    (void)SendMessageW(h_ed, EM_SETSEL, (WPARAM)-1, (LPARAM)-1);
    (void)SendMessageW(h_ed, EM_SETREADONLY, (WPARAM)TRUE, (LPARAM)0);
    (void)SendMessageW(h_ed, EM_SCROLLCARET, 0u, 0u);
}

/* -------------------------------------------------------------------------- */
/*  内部私有函数: 配置与设备                                                   */
/* -------------------------------------------------------------------------- */

/**
 * @brief   从界面读取配置
 * @param   hwnd 主窗口
 * @param   p_cfg [out] 配置
 * @return  无
 */
static void aex_read_cfg(HWND hwnd, EXPORT_CFG_T *p_cfg)
{
    memset(p_cfg, 0, sizeof(EXPORT_CFG_T));
    aex_text(hwnd, AEX_IDC_ED_ADB, &p_cfg->adb[0], ADBP_PATH_MAX);
    aex_text(hwnd, AEX_IDC_CB_DEV, &p_cfg->serial[0], ADBP_SERIAL_MAX);
    aex_text(hwnd, AEX_IDC_ED_USER, &p_cfg->user[0], 64u);
    aex_text(hwnd, AEX_IDC_ED_PWD, &p_cfg->pwd[0], 64u);
    aex_text(hwnd, AEX_IDC_ED_SRC, &p_cfg->src[0], EXU_PATH_MAX);
    aex_text(hwnd, AEX_IDC_CB_PROC, &p_cfg->proc[0], EXU_PATH_MAX);
    aex_text(hwnd, AEX_IDC_ED_EXTRA, &p_cfg->extra[0], EXU_PATH_MAX * 2u);
    aex_text(hwnd, AEX_IDC_ED_OUT, &p_cfg->out_dir[0], EXU_PATH_MAX);
    aex_text(hwnd, AEX_IDC_ED_START, &p_cfg->start_text[0], 32u);
    aex_text(hwnd, AEX_IDC_ED_END, &p_cfg->end_text[0], 32u);
    if (SendMessageW(GetDlgItem(hwnd, (int)AEX_IDC_RD_10M), BM_GETCHECK, 0u, 0u) == BST_CHECKED) {
        p_cfg->range_mode = (uint32_t)EXU_RANGE_LAST10M;
    } else if (SendMessageW(GetDlgItem(hwnd, (int)AEX_IDC_RD_1H), BM_GETCHECK, 0u, 0u) == BST_CHECKED) {
        p_cfg->range_mode = (uint32_t)EXU_RANGE_LAST1H;
    } else if (SendMessageW(GetDlgItem(hwnd, (int)AEX_IDC_RD_TODAY), BM_GETCHECK, 0u, 0u) == BST_CHECKED) {
        p_cfg->range_mode = (uint32_t)EXU_RANGE_TODAY;
    } else if (SendMessageW(GetDlgItem(hwnd, (int)AEX_IDC_RD_CUSTOM), BM_GETCHECK, 0u, 0u) == BST_CHECKED) {
        p_cfg->range_mode = (uint32_t)EXU_RANGE_CUSTOM;
    } else {
        p_cfg->range_mode = (uint32_t)EXU_RANGE_ALL;
    }
    p_cfg->zip = (SendMessageW(GetDlgItem(hwnd, (int)AEX_IDC_CK_ZIP), BM_GETCHECK, 0u, 0u) == BST_CHECKED) ? 1u : 0u;
}

/**
 * @brief   保存配置到ini
 * @param   hwnd 主窗口
 * @return  无
 */
static void aex_save_cfg(HWND hwnd)
{
    wchar_t buf[EXU_PATH_MAX * 2u];
    uint32_t mode = 0u;

    aex_text(hwnd, AEX_IDC_ED_ADB, &buf[0], EXU_PATH_MAX);
    aex_ini_set(L"AdbPath", &buf[0]);
    aex_text(hwnd, AEX_IDC_CB_DEV, &buf[0], ADBP_SERIAL_MAX);
    aex_ini_set(L"Serial", &buf[0]);
    aex_text(hwnd, AEX_IDC_ED_USER, &buf[0], 64u);
    aex_ini_set(L"User", &buf[0]);
    aex_text(hwnd, AEX_IDC_ED_PWD, &buf[0], 64u);
    aex_ini_set(L"Password", &buf[0]);
    aex_text(hwnd, AEX_IDC_ED_SRC, &buf[0], EXU_PATH_MAX);
    aex_ini_set(L"SrcPath", &buf[0]);
    aex_text(hwnd, AEX_IDC_CB_PROC, &buf[0], EXU_PATH_MAX);
    aex_ini_set(L"Proc", &buf[0]);
    aex_text(hwnd, AEX_IDC_ED_EXTRA, &buf[0], EXU_PATH_MAX * 2u);
    aex_ini_set(L"Extra", &buf[0]);
    aex_text(hwnd, AEX_IDC_ED_OUT, &buf[0], EXU_PATH_MAX);
    aex_ini_set(L"OutDir", &buf[0]);
    aex_text(hwnd, AEX_IDC_ED_START, &buf[0], 32u);
    aex_ini_set(L"Start", &buf[0]);
    aex_text(hwnd, AEX_IDC_ED_END, &buf[0], 32u);
    aex_ini_set(L"End", &buf[0]);
    if (SendMessageW(GetDlgItem(hwnd, (int)AEX_IDC_RD_CUSTOM), BM_GETCHECK, 0u, 0u) == BST_CHECKED) {
        mode = (uint32_t)EXU_RANGE_CUSTOM;
    } else if (SendMessageW(GetDlgItem(hwnd, (int)AEX_IDC_RD_10M), BM_GETCHECK, 0u, 0u) == BST_CHECKED) {
        mode = (uint32_t)EXU_RANGE_LAST10M;
    } else if (SendMessageW(GetDlgItem(hwnd, (int)AEX_IDC_RD_1H), BM_GETCHECK, 0u, 0u) == BST_CHECKED) {
        mode = (uint32_t)EXU_RANGE_LAST1H;
    } else if (SendMessageW(GetDlgItem(hwnd, (int)AEX_IDC_RD_TODAY), BM_GETCHECK, 0u, 0u) == BST_CHECKED) {
        mode = (uint32_t)EXU_RANGE_TODAY;
    } else {
        mode = (uint32_t)EXU_RANGE_ALL;
    }
    (void)wsprintfW(&buf[0], L"%u", (unsigned int)mode);
    aex_ini_set(L"RangeMode", &buf[0]);
    aex_ini_set(L"Zip", (SendMessageW(GetDlgItem(hwnd, (int)AEX_IDC_CK_ZIP), BM_GETCHECK, 0u, 0u) == BST_CHECKED) ? L"1" : L"0");
    aex_ini_set(L"SaveLog", (SendMessageW(GetDlgItem(hwnd, (int)AEX_IDC_CK_LOG), BM_GETCHECK, 0u, 0u) == BST_CHECKED) ? L"1" : L"0");
    aex_ini_set(L"OpenAfter", (SendMessageW(GetDlgItem(hwnd, (int)AEX_IDC_CK_OPEN), BM_GETCHECK, 0u, 0u) == BST_CHECKED) ? L"1" : L"0");
}

/**
 * @brief   刷新设备列表
 * @param   hwnd 主窗口
 * @return  无
 */
static void aex_refresh_devices(HWND hwnd)
{
    ADBP_DEV_T devs[ADBP_DEV_MAX];
    uint32_t count = 0u;
    wchar_t err[ADBP_ERR_MAX];
    wchar_t adb[ADBP_PATH_MAX];
    wchar_t prev[ADBP_SERIAL_MAX];
    wchar_t text[128];
    HWND h_cb = GetDlgItem(hwnd, (int)AEX_IDC_CB_DEV);
    uint32_t i = 0u;

    aex_text(hwnd, AEX_IDC_ED_ADB, &adb[0], ADBP_PATH_MAX);
    aex_text(hwnd, AEX_IDC_CB_DEV, &prev[0], ADBP_SERIAL_MAX);
    memset(&err[0], 0, sizeof(err));
    if ((adb[0] == L'\0') || (adbp_list_devices(&adb[0], &devs[0], ADBP_DEV_MAX,
                                                &count, &err[0], ADBP_ERR_MAX) != 0)) {
        count = 0u;
        aex_log_append(hwnd, (err[0] != L'\0') ? &err[0]
                                               : L"[错误] adb 未找到, 请检查 adb 路径");
    }
    SendMessageW(h_cb, CB_RESETCONTENT, 0u, 0u);
    for (i = 0u; i < count; i++) {
        wchar_t item[ADBP_SERIAL_MAX + ADBP_STATE_MAX + 4u];

        (void)wsprintfW(&item[0], L"%s", &devs[i].serial[0]);
        (void)SendMessageW(h_cb, CB_ADDSTRING, 0u, (LPARAM)&item[0]);
    }
    g_aex_dev_count = count;
    (void)wsprintfW(&text[0], L"已发现 %u 台设备", (unsigned int)count);
    aex_set(hwnd, AEX_IDC_ST_DEVS, &text[0]);
    /* 恢复上次选中(存在则选, 否则选第一台) */
    {
        int32_t sel = -1;

        if (prev[0] != L'\0') {
            sel = (int32_t)SendMessageW(h_cb, CB_FINDSTRINGEXACT, (WPARAM)-1,
                                        (LPARAM)&prev[0]);
        }
        if ((sel < 0) && (count > 0u)) {
            sel = 0;
        }
        if (sel >= 0) {
            (void)SendMessageW(h_cb, CB_SETCURSEL, (WPARAM)sel, 0u);
        }
    }
    if (count > 0u) {
        aex_log_append(hwnd, L"[信息] 设备列表已刷新");
        aex_refresh_procs(hwnd);   /* 选中设备后自动发现进程目录 */
    }
}

/* -------------------------------------------------------------------------- */
/*  内部私有函数: 进程候选发现(设备侧子目录)                                  */
/* -------------------------------------------------------------------------- */

/** 进程发现线程上下文 */
typedef struct AEX_PROCCTX_TAG
{
    wchar_t adb[ADBP_PATH_MAX];        /**< adb 路径 */
    wchar_t serial[ADBP_SERIAL_MAX];   /**< 设备序列号 */
    wchar_t user[64];                  /**< 登录账号 */
    wchar_t pwd[64];                   /**< 登录密码 */
    wchar_t src[EXU_PATH_MAX];         /**< 日志根目录 */
} AEX_PROCCTX_T;

static volatile LONG g_aex_proc_busy = 0;   /**< 进程发现进行中 */

/**
 * @brief   进程发现线程: 登录设备并列出日志目录下一级子目录
 * @param   p_arg AEX_PROCCTX_T(线程负责释放)
 * @return  0
 */
static uint32_t __stdcall aex_proc_worker(void *p_arg)
{
    AEX_PROCCTX_T *p_ctx = (AEX_PROCCTX_T *)p_arg;
    wchar_t *p_out = (wchar_t *)HeapAlloc(GetProcessHeap(), 0u,
                                          sizeof(wchar_t) * 8192u);
    ADBP_SH sh = NULL;

    if (p_out != NULL) {
        static char cmd[1600];
        static char out[64u * 1024u];
        uint32_t out_len = 0u;
        char src_u8[EXU_PATH_MAX];
        uint32_t n = 0u;

        p_out[0] = L'\0';
        n = (uint32_t)WideCharToMultiByte(CP_UTF8, 0u, &p_ctx->src[0], -1,
                                          &src_u8[0], EXU_PATH_MAX, NULL, NULL);
        (void)n;

        /* 设备状态预检: 离线/未找到时不进入耗时的登录重试 */
        {
            ADBP_DEV_T devs[ADBP_DEV_MAX];
            uint32_t cnt = 0u;
            uint32_t k = 0u;
            uint8_t found = 0u;

            if (adbp_list_devices(&p_ctx->adb[0], &devs[0], ADBP_DEV_MAX, &cnt,
                                  NULL, 0u) == 0) {
                for (k = 0u; k < cnt; k++) {
                    if (lstrcmpW(&devs[k].serial[0], &p_ctx->serial[0]) == 0) {
                        found = 1u;
                        if (lstrcmpW(&devs[k].state[0], L"device") != 0) {
                            (void)wsprintfW(&p_out[0], L"!OFFLINE:%s", &devs[k].state[0]);
                        }
                        break;
                    }
                }
                if ((found == 0u) && (p_out[0] == L'\0')) {
                    (void)lstrcpynW(&p_out[0], L"!NODEV", 8192u);
                }
            }
        }
        if (p_out[0] != L'\0') {
            (void)PostMessageW(g_aex_hwnd, AEX_MSG_PROCS, 0u, (LPARAM)p_out);
            (void)InterlockedExchange(&g_aex_proc_busy, 0);
            (void)HeapFree(GetProcessHeap(), 0u, p_ctx);
            return 0u;
        }
        sh = adbp_sh_open(&p_ctx->adb[0], &p_ctx->serial[0], &p_ctx->user[0],
                          &p_ctx->pwd[0], 0u);
        if (sh == NULL) {
            /* 登录失败: 特殊标记, 界面据此给出可操作的错误提示 */
            lstrcpynW(&p_out[0], L"!LOGINFAIL", 8192u);
        }
        if (sh != NULL) {
            uint32_t line_start = 0u;
            uint32_t i = 0u;

            (void)wsprintfA(&cmd[0],
                            "for d in \"%s\"/*/; do [ -d \"$d\" ] && basename \"$d\"; done",
                            &src_u8[0]);
            if (adbp_sh_run(sh, &cmd[0], &out[0], (uint32_t)sizeof(out), &out_len,
                            20000u) == 0) {
                uint32_t count = 0u;

                for (i = 0u; i <= out_len; i++) {
                    if ((i == out_len) || (out[i] == '\n')) {
                        uint32_t le = i;
                        uint32_t wlen = 0u;

                        while ((le > line_start) && (out[le - 1u] == '\r')) {
                            le--;
                        }
                        /* 仅取进程目录(*.exe), 过滤归档/系统等非进程子目录 */
                        {
                            uint8_t is_exe = 0u;
                            uint32_t lex = le;

                            if ((lex - line_start) >= 4u) {
                                char c4 = out[lex - 4u];
                                char c3 = out[lex - 3u];
                                char c2 = out[lex - 2u];
                                char c1 = out[lex - 1u];

                                if ((c4 == '.') &&
                                    ((c3 == 'e') || (c3 == 'E')) &&
                                    ((c2 == 'x') || (c2 == 'X')) &&
                                    ((c1 == 'e') || (c1 == 'E'))) {
                                    is_exe = 1u;
                                }
                            }
                            if (is_exe == 0u) {
                                line_start = i + 1u;
                                continue;
                            }
                        }
                        if ((le > line_start) && (count < 64u)) {
                            uint32_t cur = (uint32_t)lstrlenW(&p_out[0]);

                            wlen = (uint32_t)MultiByteToWideChar(
                                CP_UTF8, 0u, &out[line_start], (int32_t)(le - line_start),
                                &p_out[0], 0);
                            if ((wlen > 0u) && ((cur + wlen + 2u) < 8000u)) {
                                (void)MultiByteToWideChar(CP_UTF8, 0u,
                                    &out[line_start], (int32_t)(le - line_start),
                                    &p_out[cur], (int)wlen);
                                p_out[cur + wlen] = L'\0';   /* 必须显式终结 */
                                (void)lstrcatW(&p_out[0], L"\n");
                                count++;
                            }
                        }
                        line_start = i + 1u;
                    }
                }
            }
            adbp_sh_close(sh);
        }
        (void)PostMessageW(g_aex_hwnd, AEX_MSG_PROCS, 0u, (LPARAM)p_out);
    }
    (void)InterlockedExchange(&g_aex_proc_busy, 0);
    (void)HeapFree(GetProcessHeap(), 0u, p_ctx);

    return 0u;
}

/**
 * @brief   触发进程候选刷新(异步; 需已选设备)
 * @param   hwnd 主窗口
 * @return  无
 */
static void aex_refresh_procs(HWND hwnd)
{
    AEX_PROCCTX_T *p_ctx = NULL;
    HANDLE h_thread = NULL;

    if (InterlockedCompareExchange(&g_aex_proc_busy, 1, 0) != 0) {
        return;   /* 已有刷新进行中 */
    }
    p_ctx = (AEX_PROCCTX_T *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                                       sizeof(AEX_PROCCTX_T));
    if (p_ctx == NULL) {
        (void)InterlockedExchange(&g_aex_proc_busy, 0);
        return;
    }
    aex_text(hwnd, AEX_IDC_ED_ADB, &p_ctx->adb[0], ADBP_PATH_MAX);
    aex_text(hwnd, AEX_IDC_CB_DEV, &p_ctx->serial[0], ADBP_SERIAL_MAX);
    aex_text(hwnd, AEX_IDC_ED_USER, &p_ctx->user[0], 64u);
    aex_text(hwnd, AEX_IDC_ED_PWD, &p_ctx->pwd[0], 64u);
    aex_text(hwnd, AEX_IDC_ED_SRC, &p_ctx->src[0], EXU_PATH_MAX);
    if ((p_ctx->adb[0] == L'\0') || (p_ctx->serial[0] == L'\0') ||
        (p_ctx->src[0] == L'\0')) {
        (void)HeapFree(GetProcessHeap(), 0u, p_ctx);
        (void)InterlockedExchange(&g_aex_proc_busy, 0);
        return;
    }
    aex_log_append(g_aex_hwnd, L"[信息] 正在发现进程目录…");
    h_thread = (HANDLE)_beginthreadex(NULL, 0u, &aex_proc_worker, p_ctx, 0u, NULL);
    if (h_thread == NULL) {
        (void)HeapFree(GetProcessHeap(), 0u, p_ctx);
        (void)InterlockedExchange(&g_aex_proc_busy, 0);
        return;
    }
    (void)CloseHandle(h_thread);
}

/* -------------------------------------------------------------------------- */
/*  内部私有函数: 工作线程                                                     */
/* -------------------------------------------------------------------------- */

/**
 * @brief   工作线程日志回调(堆拷贝后投递)
 * @param   p_line 日志行
 * @param   p_user 上下文(未用)
 * @return  无
 */
static void aex_worker_log(const wchar_t *p_line, void *p_user)
{
    wchar_t *p_copy = (wchar_t *)HeapAlloc(GetProcessHeap(), 0u,
                                           ((SIZE_T)lstrlenW(p_line) + 1u) * sizeof(wchar_t));

    (void)p_user;
    if (p_copy == NULL) {
        return;
    }
    (void)lstrcpynW(p_copy, p_line, (int)(lstrlenW(p_line) + 1u));
    (void)PostMessageW(g_aex_hwnd, AEX_MSG_LOG, 0u, (LPARAM)p_copy);
}

/**
 * @brief   工作线程进度回调
 * @param   done  已完成
 * @param   total 总数
 * @param   p_user 上下文(未用)
 * @return  无
 */
static void aex_worker_prog(uint32_t done, uint32_t total, void *p_user)
{
    (void)p_user;
    (void)PostMessageW(g_aex_hwnd, AEX_MSG_PROG, (WPARAM)done, (LPARAM)total);
}

/**
 * @brief   工作线程体
 * @param   p_arg 上下文
 * @return  0
 */
static uint32_t __stdcall aex_worker(void *p_arg)
{
    AEX_CTX_T *p_ctx = (AEX_CTX_T *)p_arg;
    wchar_t *p_result = (wchar_t *)HeapAlloc(GetProcessHeap(), 0u,
                                             EXU_PATH_MAX * sizeof(wchar_t));
    int32_t rc = -1;

    if (p_result != NULL) {
        p_result[0] = L'\0';
        rc = export_job_run(&p_ctx->cfg, &p_ctx->cancel, &aex_worker_log,
                            &aex_worker_prog, NULL, p_result, EXU_PATH_MAX);
    }
    (void)PostMessageW(g_aex_hwnd, AEX_MSG_DONE, (WPARAM)rc, (LPARAM)p_result);

    return 0u;
}

/**
 * @brief   开始导出
 * @param   hwnd 主窗口
 * @return  无
 */
static void aex_start(HWND hwnd)
{
    wchar_t adb[ADBP_PATH_MAX];
    wchar_t out[EXU_PATH_MAX];
    wchar_t msg[256];

    if (g_aex_running != 0u) {
        return;
    }
    aex_read_cfg(hwnd, &g_aex_ctx.cfg);
    if (g_aex_ctx.cfg.adb[0] == L'\0') {
        (void)MessageBoxW(hwnd, L"未找到 adb.exe，请填写或浏览选择 adb 路径。",
                          L"ADB 日志导出", MB_OK | MB_ICONWARNING);
        return;
    }
    if (g_aex_ctx.cfg.serial[0] == L'\0') {
        (void)MessageBoxW(hwnd, L"未选择设备，请先刷新并选择序列号。",
                          L"ADB 日志导出", MB_OK | MB_ICONWARNING);
        return;
    }
    aex_text(hwnd, AEX_IDC_ED_OUT, &out[0], EXU_PATH_MAX);
    if (out[0] == L'\0') {
        (void)MessageBoxW(hwnd, L"请选择输出目录。", L"ADB 日志导出",
                          MB_OK | MB_ICONWARNING);
        return;
    }
    /* 设备在线检查: 离线时提前告警 */
    {
        ADBP_DEV_T devs[ADBP_DEV_MAX];
        uint32_t cnt = 0u;
        uint32_t k = 0u;
        uint8_t found = 0u;

        if (adbp_list_devices(&g_aex_ctx.cfg.adb[0], &devs[0], ADBP_DEV_MAX, &cnt,
                              NULL, 0u) == 0) {
            for (k = 0u; k < cnt; k++) {
                if (lstrcmpW(&devs[k].serial[0], &g_aex_ctx.cfg.serial[0]) == 0) {
                    found = 1u;
                    if (lstrcmpW(&devs[k].state[0], L"device") != 0) {
                        (void)wsprintfW(&msg[0],
                            L"设备当前状态为 %s(离线/未授权)，请检查USB连接后点 刷新设备。",
                            &devs[k].state[0]);
                        (void)MessageBoxW(hwnd, &msg[0], L"ADB 日志导出",
                                          MB_OK | MB_ICONWARNING);
                        return;
                    }
                    break;
                }
            }
        }
        if (found == 0u) {
            (void)MessageBoxW(hwnd, L"未找到所选设备，请刷新设备列表后重试。",
                              L"ADB 日志导出", MB_OK | MB_ICONWARNING);
            return;
        }
    }
    if (CreateDirectoryW(&out[0], NULL) == 0) {
        DWORD err = GetLastError();

        if ((err != ERROR_ALREADY_EXISTS) && (err != ERROR_FILE_EXISTS)) {
            (void)wsprintfW(&msg[0], L"无法创建输出目录: %s", &out[0]);
            (void)MessageBoxW(hwnd, &msg[0], L"ADB 日志导出", MB_OK | MB_ICONERROR);
            return;
        }
    }
    aex_save_cfg(hwnd);
    g_aex_ctx.hwnd = hwnd;
    g_aex_ctx.cancel = 0;
    g_aex_ctx.h_thread = (HANDLE)_beginthreadex(NULL, 0u, &aex_worker, &g_aex_ctx,
                                                0u, NULL);
    if (g_aex_ctx.h_thread == NULL) {
        (void)MessageBoxW(hwnd, L"创建导出线程失败", L"ADB 日志导出",
                          MB_OK | MB_ICONERROR);
        return;
    }
    g_aex_running = 1u;
    (void)EnableWindow(GetDlgItem(hwnd, (int)AEX_IDC_BTN_START), FALSE);
    (void)EnableWindow(GetDlgItem(hwnd, (int)AEX_IDC_BTN_STOP), TRUE);
    aex_set(hwnd, AEX_IDC_ST_STATUS, L"导出中…");
    aex_log_append(hwnd, L"[信息] ---------------- 开始导出 ----------------");
    aex_text(hwnd, AEX_IDC_ED_ADB, &adb[0], ADBP_PATH_MAX);
    (void)adb;
}

/**
 * @brief   打开结果/输出目录
 * @param   hwnd 主窗口
 * @return  无
 */
static void aex_open_out(HWND hwnd)
{
    wchar_t out[EXU_PATH_MAX];

    if (g_aex_result[0] != L'\0') {
        (void)ShellExecuteW(hwnd, L"open", &g_aex_result[0], NULL, NULL, SW_SHOWNORMAL);
        return;
    }
    aex_text(hwnd, AEX_IDC_ED_OUT, &out[0], EXU_PATH_MAX);
    if (out[0] != L'\0') {
        (void)CreateDirectoryW(&out[0], NULL);
        (void)ShellExecuteW(hwnd, L"open", &out[0], NULL, NULL, SW_SHOWNORMAL);
    }
}

/**
 * @brief   浏览选择目录
 * @param   hwnd  主窗口
 * @param   id    目标edit
 * @return  无
 */
static void aex_browse_dir(HWND hwnd, uint32_t id)
{
    BROWSEINFOW bi;
    LPITEMIDLIST pidl = NULL;
    wchar_t path[MAX_PATH];

    memset(&bi, 0, sizeof(bi));
    bi.hwndOwner = hwnd;
    bi.lpszTitle = L"选择目录";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    pidl = SHBrowseForFolderW(&bi);
    if (pidl == NULL) {
        return;
    }
    memset(&path[0], 0, sizeof(path));
    if (SHGetPathFromIDListW(pidl, &path[0]) != 0) {
        aex_set(hwnd, id, &path[0]);
    }
    (void)CoTaskMemFree(pidl);
}

/**
 * @brief   浏览选择文件(adb.exe)
 * @param   hwnd 主窗口
 * @return  无
 */
static void aex_browse_adb(HWND hwnd)
{
    OPENFILENAMEW ofn;
    wchar_t path[MAX_PATH];

    memset(&ofn, 0, sizeof(ofn));
    memset(&path[0], 0, sizeof(path));
    ofn.lStructSize = (DWORD)sizeof(ofn);
    ofn.hwndOwner = hwnd;
    ofn.lpstrFilter = L"adb.exe\0adb.exe\0可执行文件\0*.exe\0所有文件\0*.*\0";
    ofn.lpstrFile = &path[0];
    ofn.nMaxFile = (DWORD)MAX_PATH;
    ofn.Flags = (DWORD)(OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY);
    if (GetOpenFileNameW(&ofn) != 0) {
        aex_set(hwnd, AEX_IDC_ED_ADB, &path[0]);
    }
}

/* -------------------------------------------------------------------------- */
/*  内部私有函数: 布局                                                         */
/* -------------------------------------------------------------------------- */

/**
 * @brief   按客户区排布控件
 * @param   hwnd 主窗口
 * @return  无
 */
static void aex_layout(HWND hwnd)
{
    RECT rc = {0};
    uint32_t cw = 0u;
    uint32_t ch = 0u;
    uint32_t m = AEX_MARGIN;
    uint32_t label_w = 96u;          /* 统一标签列宽 */
    uint32_t cx = 0u;                /* 控件起始X(统一对齐列) */
    uint32_t y = 10u;
    uint32_t inner_w = 0u;
    uint32_t i = 0u;

    GetClientRect(hwnd, &rc);
    cw = (uint32_t)(rc.right - rc.left);
    ch = (uint32_t)(rc.bottom - rc.top);
    if (cw < 520u) {
        return;
    }
    inner_w = cw - (m * 2u);
    cx = m + label_w;

    for (i = 0u; i < 4u; i++) {
        (void)MoveWindow(GetDlgItem(hwnd, (int)(AEX_IDC_ST_TITLE_BASE + i)),
                         (int)m, (int)y, (int)inner_w, 20, TRUE);
        y += 22u;
        if (i == 0u) {
            (void)MoveWindow(GetDlgItem(hwnd, (int)(AEX_IDC_ST_LABEL_BASE + 0u)),
                             (int)m, (int)(y + 4u), (int)label_w, AEX_ROW_H, TRUE);
            (void)MoveWindow(GetDlgItem(hwnd, (int)AEX_IDC_CB_DEV),
                             (int)cx, (int)y, 320, 220, TRUE);
            (void)MoveWindow(GetDlgItem(hwnd, (int)AEX_IDC_BTN_REFRESH),
                             (int)(cx + 328u), (int)y, 96, AEX_ROW_H, TRUE);
            (void)MoveWindow(GetDlgItem(hwnd, (int)AEX_IDC_ST_DEVS),
                             (int)(cw - m - 128u), (int)(y + 4u), 128, AEX_ROW_H, TRUE);
            y += 34u;
        } else if (i == 1u) {
            (void)MoveWindow(GetDlgItem(hwnd, (int)(AEX_IDC_ST_LABEL_BASE + 1u)),
                             (int)m, (int)(y + 4u), (int)label_w, AEX_ROW_H, TRUE);
            {
                uint32_t x = cx;
                const uint32_t ids[5u] = {AEX_IDC_RD_10M, AEX_IDC_RD_1H, AEX_IDC_RD_TODAY,
                                          AEX_IDC_RD_ALL, AEX_IDC_RD_CUSTOM};
                const uint32_t ws[5u] = {112u, 104u, 72u, 72u, 120u};
                uint32_t k = 0u;

                for (k = 0u; k < 5u; k++) {
                    (void)MoveWindow(GetDlgItem(hwnd, (int)ids[k]), (int)x, (int)y,
                                     (int)ws[k], AEX_ROW_H, TRUE);
                    x += ws[k] + 6u;
                }
            }
            y += 32u;
            (void)MoveWindow(GetDlgItem(hwnd, (int)(AEX_IDC_ST_LABEL_BASE + 2u)),
                             (int)m, (int)(y + 4u), (int)label_w, AEX_ROW_H, TRUE);
            (void)MoveWindow(GetDlgItem(hwnd, (int)AEX_IDC_ED_START),
                             (int)cx, (int)y, 196, AEX_ROW_H, TRUE);
            (void)MoveWindow(GetDlgItem(hwnd, (int)(AEX_IDC_ST_LABEL_BASE + 3u)),
                             (int)(cx + 202u), (int)(y + 4u), 20, AEX_ROW_H, TRUE);
            (void)MoveWindow(GetDlgItem(hwnd, (int)AEX_IDC_ED_END),
                             (int)(cx + 226u), (int)y, 196, AEX_ROW_H, TRUE);
            y += 34u;
        } else if (i == 2u) {
            (void)MoveWindow(GetDlgItem(hwnd, (int)(AEX_IDC_ST_LABEL_BASE + 4u)),
                             (int)m, (int)(y + 4u), (int)label_w, AEX_ROW_H, TRUE);
            (void)MoveWindow(GetDlgItem(hwnd, (int)AEX_IDC_ED_SRC),
                             (int)cx, (int)y, (int)(cw - m - cx), AEX_ROW_H, TRUE);
            y += 34u;
            (void)MoveWindow(GetDlgItem(hwnd, (int)(AEX_IDC_ST_LABEL_BASE + 5u)),
                             (int)m, (int)(y + 4u), (int)label_w, AEX_ROW_H, TRUE);
            (void)MoveWindow(GetDlgItem(hwnd, (int)AEX_IDC_CB_PROC),
                             (int)cx, (int)y, 190, 220, TRUE);
            (void)MoveWindow(GetDlgItem(hwnd, (int)AEX_IDC_BTN_REPROC),
                             (int)(cx + 198u), (int)y, 88, AEX_ROW_H, TRUE);
            (void)MoveWindow(GetDlgItem(hwnd, (int)(AEX_IDC_ST_LABEL_BASE + 6u)),
                             (int)(cx + 296u), (int)(y + 4u), 70, AEX_ROW_H, TRUE);
            (void)MoveWindow(GetDlgItem(hwnd, (int)AEX_IDC_ED_EXTRA),
                             (int)(cx + 370u), (int)y,
                             (int)(cw - m - cx - 370u), AEX_ROW_H, TRUE);
            y += 34u;
        } else {
            (void)MoveWindow(GetDlgItem(hwnd, (int)(AEX_IDC_ST_LABEL_BASE + 7u)),
                             (int)m, (int)(y + 4u), 56, AEX_ROW_H, TRUE);
            (void)MoveWindow(GetDlgItem(hwnd, (int)AEX_IDC_ED_USER),
                             (int)(m + 58u), (int)y, 110, AEX_ROW_H, TRUE);
            (void)MoveWindow(GetDlgItem(hwnd, (int)(AEX_IDC_ST_LABEL_BASE + 8u)),
                             (int)(m + 178u), (int)(y + 4u), 56, AEX_ROW_H, TRUE);
            (void)MoveWindow(GetDlgItem(hwnd, (int)AEX_IDC_ED_PWD),
                             (int)(m + 236u), (int)y, 130, AEX_ROW_H, TRUE);
            (void)MoveWindow(GetDlgItem(hwnd, (int)(AEX_IDC_ST_LABEL_BASE + 9u)),
                             (int)(m + 376u), (int)(y + 4u), 56, AEX_ROW_H, TRUE);
            (void)MoveWindow(GetDlgItem(hwnd, (int)AEX_IDC_ED_ADB),
                             (int)(m + 434u), (int)y,
                             (int)(cw - m - 434u - 68u), AEX_ROW_H, TRUE);
            (void)MoveWindow(GetDlgItem(hwnd, (int)AEX_IDC_BTN_ADB),
                             (int)(cw - m - 60u), (int)y, 60, AEX_ROW_H, TRUE);
            y += 34u;
            (void)MoveWindow(GetDlgItem(hwnd, (int)(AEX_IDC_ST_LABEL_BASE + 10u)),
                             (int)m, (int)(y + 4u), (int)label_w, AEX_ROW_H, TRUE);
            (void)MoveWindow(GetDlgItem(hwnd, (int)AEX_IDC_ED_OUT),
                             (int)cx, (int)y, (int)(cw - m - cx - 68u), AEX_ROW_H, TRUE);
            (void)MoveWindow(GetDlgItem(hwnd, (int)AEX_IDC_BTN_OUT),
                             (int)(cw - m - 60u), (int)y, 60, AEX_ROW_H, TRUE);
            y += 34u;
            (void)MoveWindow(GetDlgItem(hwnd, (int)AEX_IDC_CK_ZIP),
                             (int)cx, (int)y, 200, AEX_ROW_H, TRUE);
            (void)MoveWindow(GetDlgItem(hwnd, (int)AEX_IDC_CK_LOG),
                             (int)(cx + 208u), (int)y, 170, AEX_ROW_H, TRUE);
            (void)MoveWindow(GetDlgItem(hwnd, (int)AEX_IDC_CK_OPEN),
                             (int)(cx + 386u), (int)y, 170, AEX_ROW_H, TRUE);
            y += 40u;
        }
    }

    (void)MoveWindow(GetDlgItem(hwnd, (int)AEX_IDC_BTN_START),
                     (int)m, (int)y, 110, 32, TRUE);
    (void)MoveWindow(GetDlgItem(hwnd, (int)AEX_IDC_BTN_STOP),
                     (int)(m + 118u), (int)y, 84, 32, TRUE);
    (void)MoveWindow(GetDlgItem(hwnd, (int)AEX_IDC_BTN_OPENOUT),
                     (int)(m + 210u), (int)y, 120, 32, TRUE);
    (void)MoveWindow(GetDlgItem(hwnd, (int)AEX_IDC_ST_STATUS),
                     (int)(m + 338u), (int)(y + 7u),
                     (int)(cw - m * 2u - 338u), AEX_ROW_H, TRUE);
    y += 40u;

    if (y < ch) {
        (void)MoveWindow(GetDlgItem(hwnd, (int)AEX_IDC_ED_LOG),
                         (int)m, (int)y, (int)inner_w, (int)(ch - y - m), TRUE);
    }
}

/* -------------------------------------------------------------------------- */
/*  内部私有函数: 控件创建与配置加载                                           */
/* -------------------------------------------------------------------------- */

/**
 * @brief   创建全部子控件
 * @param   hwnd 主窗口
 * @return  无
 */
static void aex_create_controls(HWND hwnd)
{
    uint32_t i = 0u;
    static const wchar_t *const labels[11u] =
    {
        L"设备:", L"时间范围:", L"起止时间:", L"至", L"日志路径:", L"进程:",
        L"额外路径:", L"账号:", L"密码:", L"adb 路径:", L"输出目录:"
    };
    static const wchar_t *const radios[5u] =
    {
        L"最近10分钟", L"最近1小时", L"今天", L"全部", L"指定时间段"
    };
    const uint32_t radio_ids[5u] = {AEX_IDC_RD_10M, AEX_IDC_RD_1H, AEX_IDC_RD_TODAY,
                                    AEX_IDC_RD_ALL, AEX_IDC_RD_CUSTOM};

    for (i = 0u; i < 11u; i++) {
        (void)aex_child(hwnd, L"STATIC", labels[i], SS_LEFT,
                        AEX_IDC_ST_LABEL_BASE + i, UI_FONT_KIND_BTN);
    }
    (void)aex_child(hwnd, L"COMBOBOX", L"",
                    (uint32_t)(CBS_DROPDOWNLIST | WS_VSCROLL),
                    AEX_IDC_CB_DEV, UI_FONT_KIND_EDIT);
    (void)aex_child(hwnd, L"BUTTON", L"刷新设备", BS_PUSHBUTTON, AEX_IDC_BTN_REFRESH,
                    UI_FONT_KIND_BTN);
    (void)aex_child(hwnd, L"BUTTON", L"刷新进程", BS_PUSHBUTTON, AEX_IDC_BTN_REPROC,
                    UI_FONT_KIND_BTN);
    {
        static const wchar_t *const titles[4u] =
        {
            L"◆ 设备", L"◆ 时间范围", L"◆ 导出源", L"◆ 登录与输出"
        };
        uint32_t ti = 0u;

        for (ti = 0u; ti < 4u; ti++) {
            (void)aex_child(hwnd, L"STATIC", titles[ti], SS_LEFT,
                            AEX_IDC_ST_TITLE_BASE + ti, UI_FONT_KIND_BTN);
        }
    }
    (void)aex_child(hwnd, L"STATIC", L"已发现 0 台设备", SS_LEFT, AEX_IDC_ST_DEVS,
                    UI_FONT_KIND_BTN);
    for (i = 0u; i < 5u; i++) {
        (void)aex_child(hwnd, L"BUTTON", radios[i],
                        (uint32_t)(BS_AUTORADIOBUTTON | ((i == 0u) ? WS_GROUP : 0u)),
                        radio_ids[i], UI_FONT_KIND_BTN);
    }
    (void)aex_child(hwnd, L"EDIT", L"", (uint32_t)(ES_AUTOHSCROLL | WS_BORDER),
                    AEX_IDC_ED_START, UI_FONT_KIND_EDIT);
    (void)aex_child(hwnd, L"EDIT", L"", (uint32_t)(ES_AUTOHSCROLL | WS_BORDER),
                    AEX_IDC_ED_END, UI_FONT_KIND_EDIT);
    (void)aex_child(hwnd, L"EDIT", L"", (uint32_t)(ES_AUTOHSCROLL | WS_BORDER),
                    AEX_IDC_ED_SRC, UI_FONT_KIND_EDIT);
    (void)aex_child(hwnd, L"COMBOBOX", L"",
                    (uint32_t)(CBS_DROPDOWN | WS_VSCROLL | WS_BORDER),
                    AEX_IDC_CB_PROC, UI_FONT_KIND_EDIT);
    (void)aex_child(hwnd, L"EDIT", L"", (uint32_t)(ES_AUTOHSCROLL | WS_BORDER),
                    AEX_IDC_ED_EXTRA, UI_FONT_KIND_EDIT);
    (void)aex_child(hwnd, L"EDIT", L"", (uint32_t)(ES_AUTOHSCROLL | WS_BORDER),
                    AEX_IDC_ED_USER, UI_FONT_KIND_EDIT);
    (void)aex_child(hwnd, L"EDIT", L"", (uint32_t)(ES_AUTOHSCROLL | ES_PASSWORD | WS_BORDER),
                    AEX_IDC_ED_PWD, UI_FONT_KIND_EDIT);
    (void)aex_child(hwnd, L"EDIT", L"", (uint32_t)(ES_AUTOHSCROLL | WS_BORDER),
                    AEX_IDC_ED_ADB, UI_FONT_KIND_EDIT);
    (void)aex_child(hwnd, L"BUTTON", L"浏览", BS_PUSHBUTTON, AEX_IDC_BTN_ADB,
                    UI_FONT_KIND_BTN);
    (void)aex_child(hwnd, L"EDIT", L"", (uint32_t)(ES_AUTOHSCROLL | WS_BORDER),
                    AEX_IDC_ED_OUT, UI_FONT_KIND_EDIT);
    (void)aex_child(hwnd, L"BUTTON", L"浏览", BS_PUSHBUTTON, AEX_IDC_BTN_OUT,
                    UI_FONT_KIND_BTN);
    (void)aex_child(hwnd, L"BUTTON", L"导出后压缩为 zip", BS_AUTOCHECKBOX,
                    AEX_IDC_CK_ZIP, UI_FONT_KIND_BTN);
    (void)aex_child(hwnd, L"BUTTON", L"保存导出日志", BS_AUTOCHECKBOX,
                    AEX_IDC_CK_LOG, UI_FONT_KIND_BTN);
    (void)aex_child(hwnd, L"BUTTON", L"完成后打开目录", BS_AUTOCHECKBOX,
                    AEX_IDC_CK_OPEN, UI_FONT_KIND_BTN);
    (void)aex_child(hwnd, L"BUTTON", L"开始导出", BS_PUSHBUTTON, AEX_IDC_BTN_START,
                    UI_FONT_KIND_BTN);
    (void)aex_child(hwnd, L"BUTTON", L"停止", BS_PUSHBUTTON, AEX_IDC_BTN_STOP,
                    UI_FONT_KIND_BTN);
    (void)aex_child(hwnd, L"BUTTON", L"打开输出目录", BS_PUSHBUTTON, AEX_IDC_BTN_OPENOUT,
                    UI_FONT_KIND_BTN);
    (void)aex_child(hwnd, L"STATIC", L"就绪", SS_LEFT, AEX_IDC_ST_STATUS,
                    UI_FONT_KIND_BTN);
    {
        HWND h_log = aex_child(hwnd, L"EDIT", L"",
                               (uint32_t)(ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL |
                                          WS_VSCROLL | WS_HSCROLL | WS_BORDER),
                               AEX_IDC_ED_LOG, UI_FONT_KIND_EDIT);

        (void)SendMessageW(h_log, EM_SETLIMITTEXT, (WPARAM)(512u * 1024u), (LPARAM)0);
    }
    (void)EnableWindow(GetDlgItem(hwnd, (int)AEX_IDC_BTN_STOP), FALSE);
}

/**
 * @brief   加载配置到界面
 * @param   hwnd 主窗口
 * @return  无
 */
static void aex_load_cfg(HWND hwnd)
{
    wchar_t buf[EXU_PATH_MAX * 2u];
    wchar_t exe_dir[EXU_PATH_MAX];
    uint32_t mode = 0u;
    int64_t now = exu_now();
    wchar_t t1[32];
    wchar_t t2[32];

    /* 默认输出目录: exe同目录\exports */
    {
        uint32_t i = 0u;
        int32_t last = -1;

        (void)GetModuleFileNameW(NULL, &exe_dir[0], EXU_PATH_MAX);
        for (i = 0u; (exe_dir[i] != L'\0') && (i < EXU_PATH_MAX); i++) {
            if (exe_dir[i] == L'\\') {
                last = (int32_t)i;
            }
        }
        if (last >= 0) {
            exe_dir[last] = L'\0';
        }
    }
    (void)wsprintfW(&buf[0], L"%s\\exports", &exe_dir[0]);
    aex_ini_get(L"OutDir", &buf[0], &buf[0], EXU_PATH_MAX);
    aex_set(hwnd, AEX_IDC_ED_OUT, &buf[0]);

    aex_ini_get(L"AdbPath", L"", &buf[0], EXU_PATH_MAX);
    if ((buf[0] == L'\0') || (GetFileAttributesW(&buf[0]) == INVALID_FILE_ATTRIBUTES)) {
        if (adbp_find_adb(&buf[0], &buf[0], ADBP_PATH_MAX) == 0u) {
            buf[0] = L'\0';
        }
    }
    aex_set(hwnd, AEX_IDC_ED_ADB, &buf[0]);

    aex_ini_get(L"User", L"root", &buf[0], 64u);
    aex_set(hwnd, AEX_IDC_ED_USER, &buf[0]);
    aex_ini_get(L"Password", L"Yaxon@root2025", &buf[0], 64u);
    aex_set(hwnd, AEX_IDC_ED_PWD, &buf[0]);
    aex_ini_get(L"SrcPath", L"/mnt/sdisk/yx_log", &buf[0], EXU_PATH_MAX);
    aex_set(hwnd, AEX_IDC_ED_SRC, &buf[0]);
    aex_ini_get(L"Proc", L"全部", &buf[0], EXU_PATH_MAX);
    aex_set(hwnd, AEX_IDC_CB_PROC, &buf[0]);
    {
        /* 进程候选从设备动态发现(设备选中后异步刷新), 缺省仅"全部" */
        HWND h_cb = GetDlgItem(hwnd, (int)AEX_IDC_CB_PROC);

        (void)SendMessageW(h_cb, CB_ADDSTRING, 0u, (LPARAM)L"全部");
    }
    aex_ini_get(L"Extra", L"", &buf[0], EXU_PATH_MAX * 2u);
    aex_set(hwnd, AEX_IDC_ED_EXTRA, &buf[0]);
    aex_ini_get(L"Serial", L"", &buf[0], ADBP_SERIAL_MAX);
    (void)buf;

    exu_format_dt(now - 3600, &t1[0], 32u);
    exu_format_dt(now, &t2[0], 32u);
    aex_ini_get(L"Start", &t1[0], &buf[0], 32u);
    aex_set(hwnd, AEX_IDC_ED_START, &buf[0]);
    aex_ini_get(L"End", &t2[0], &buf[0], 32u);
    aex_set(hwnd, AEX_IDC_ED_END, &buf[0]);

    mode = aex_ini_get_uint(L"RangeMode", (uint32_t)EXU_RANGE_ALL);
    {
        uint32_t ids[5u] = {AEX_IDC_RD_10M, AEX_IDC_RD_1H, AEX_IDC_RD_TODAY,
                            AEX_IDC_RD_ALL, AEX_IDC_RD_CUSTOM};
        uint32_t pick = (mode < 5u) ? mode : 3u;

        (void)SendMessageW(GetDlgItem(hwnd, (int)ids[pick]), BM_SETCHECK, BST_CHECKED, 0u);
        (void)EnableWindow(GetDlgItem(hwnd, (int)AEX_IDC_ED_START),
                           (pick == (uint32_t)EXU_RANGE_CUSTOM) ? TRUE : FALSE);
        (void)EnableWindow(GetDlgItem(hwnd, (int)AEX_IDC_ED_END),
                           (pick == (uint32_t)EXU_RANGE_CUSTOM) ? TRUE : FALSE);
    }
    (void)SendMessageW(GetDlgItem(hwnd, (int)AEX_IDC_CK_ZIP), BM_SETCHECK,
                       (aex_ini_get_uint(L"Zip", 1u) != 0u) ? BST_CHECKED : BST_UNCHECKED, 0u);
    (void)SendMessageW(GetDlgItem(hwnd, (int)AEX_IDC_CK_LOG), BM_SETCHECK,
                       (aex_ini_get_uint(L"SaveLog", 1u) != 0u) ? BST_CHECKED : BST_UNCHECKED, 0u);
    (void)SendMessageW(GetDlgItem(hwnd, (int)AEX_IDC_CK_OPEN), BM_SETCHECK,
                       (aex_ini_get_uint(L"OpenAfter", 1u) != 0u) ? BST_CHECKED : BST_UNCHECKED, 0u);
}

/* -------------------------------------------------------------------------- */
/*  内部私有函数: 消息处理                                                     */
/* -------------------------------------------------------------------------- */

/**
 * @brief   导出完成收尾
 * @param   hwnd 主窗口
 * @param   rc   结果码
 * @param   p_path 结果路径(堆, 可NULL; 本函数负责释放)
 * @return  无
 */
static void aex_on_done(HWND hwnd, int32_t rc, wchar_t *p_path)
{
    wchar_t out[EXU_PATH_MAX];
    wchar_t log_path[EXU_PATH_MAX];

    g_aex_result[0] = L'\0';
    if (p_path != NULL) {
        (void)lstrcpynW(&g_aex_result[0], p_path, EXU_PATH_MAX);
    }
    if (rc == 0) {
        aex_set(hwnd, AEX_IDC_ST_STATUS, L"导出完成");
        aex_log_append(hwnd, L"[信息] 导出完成");
    } else if (rc == -2) {
        aex_set(hwnd, AEX_IDC_ST_STATUS, L"已停止(保留已导出内容)");
    } else {
        aex_set(hwnd, AEX_IDC_ST_STATUS, L"导出失败(见日志)");
        aex_log_append(hwnd, L"[错误] 导出失败");
    }

    /* 保存导出日志文件 */
    if (SendMessageW(GetDlgItem(hwnd, (int)AEX_IDC_CK_LOG), BM_GETCHECK, 0u, 0u) == BST_CHECKED) {
        wchar_t *p_log = NULL;
        uint32_t len = (uint32_t)SendMessageW(GetDlgItem(hwnd, (int)AEX_IDC_ED_LOG),
                                              WM_GETTEXTLENGTH, 0u, 0u);

        if (len > 0u) {
            p_log = (wchar_t *)HeapAlloc(GetProcessHeap(), 0u,
                                         ((SIZE_T)len + 2u) * sizeof(wchar_t));
            if (p_log != NULL) {
                HANDLE hf = NULL;

                (void)SendMessageW(GetDlgItem(hwnd, (int)AEX_IDC_ED_LOG),
                                   WM_GETTEXT, (WPARAM)(len + 1u), (LPARAM)p_log);
                SYSTEMTIME st_log;

                memset(&st_log, 0, sizeof(st_log));
                GetLocalTime(&st_log);
                aex_text(hwnd, AEX_IDC_ED_OUT, &out[0], EXU_PATH_MAX);
                (void)wsprintfW(&log_path[0],
                                L"%s\\export_log_%04u%02u%02u_%02u%02u%02u.txt",
                                &out[0], (unsigned int)st_log.wYear,
                                (unsigned int)st_log.wMonth, (unsigned int)st_log.wDay,
                                (unsigned int)st_log.wHour, (unsigned int)st_log.wMinute,
                                (unsigned int)st_log.wSecond);
                hf = CreateFileW(&log_path[0], GENERIC_WRITE, 0u, NULL, CREATE_ALWAYS,
                                 FILE_ATTRIBUTE_NORMAL, NULL);
                if (hf != INVALID_HANDLE_VALUE) {
                    DWORD written = 0u;
                    int32_t n = WideCharToMultiByte(CP_UTF8, 0u, p_log, -1, NULL, 0u,
                                                    NULL, NULL);

                    if (n > 1) {
                        char *p_u8 = (char *)HeapAlloc(GetProcessHeap(), 0u, (SIZE_T)n);

                        if (p_u8 != NULL) {
                            (void)WideCharToMultiByte(CP_UTF8, 0u, p_log, -1, p_u8, n,
                                                      NULL, NULL);
                            (void)WriteFile(hf, p_u8, (DWORD)(n - 1), &written, NULL);
                            (void)HeapFree(GetProcessHeap(), 0u, p_u8);
                        }
                    }
                    (void)CloseHandle(hf);
                }
                (void)HeapFree(GetProcessHeap(), 0u, p_log);
            }
        }
    }

    /* 打开目录 */
    if ((rc == 0) &&
        (SendMessageW(GetDlgItem(hwnd, (int)AEX_IDC_CK_OPEN), BM_GETCHECK, 0u, 0u) == BST_CHECKED)) {
        if (g_aex_result[0] != L'\0') {
            uint32_t rl = (uint32_t)lstrlenW(&g_aex_result[0]);
            wchar_t param[EXU_PATH_MAX + 16u];

            if ((rl > 4u) && (lstrcmpiW(&g_aex_result[rl - 4u], L".zip") == 0)) {
                (void)wsprintfW(&param[0], L"/select,\"%s\"", &g_aex_result[0]);
                (void)ShellExecuteW(hwnd, L"open", L"explorer.exe", &param[0], NULL,
                                    SW_SHOWNORMAL);
            } else {
                (void)ShellExecuteW(hwnd, L"open", &g_aex_result[0], NULL, NULL,
                                    SW_SHOWNORMAL);
            }
        }
    }

    if (p_path != NULL) {
        (void)HeapFree(GetProcessHeap(), 0u, p_path);
    }
    g_aex_running = 0u;
    (void)EnableWindow(GetDlgItem(hwnd, (int)AEX_IDC_BTN_START), TRUE);
    (void)EnableWindow(GetDlgItem(hwnd, (int)AEX_IDC_BTN_STOP), FALSE);
}

static void aex_on_command(HWND hwnd, uint32_t id, uint32_t code)
{
    /* 设备切换 / 日志路径变更: 刷新进程候选 */
    if ((id == AEX_IDC_CB_DEV) && (code == 1u)) {          /* CBN_SELCHANGE */
        aex_refresh_procs(hwnd);
        return;
    }
    if ((id == AEX_IDC_ED_SRC) && (code == 0x0200u)) {     /* EN_KILLFOCUS */
        aex_refresh_procs(hwnd);
        return;
    }
    if (code == (uint32_t)BN_CLICKED) {
        switch (id)
        {
            case AEX_IDC_BTN_REFRESH:
            {
                aex_refresh_devices(hwnd);
                break;
            }
            case AEX_IDC_BTN_REPROC:
            {
                aex_refresh_procs(hwnd);
                break;
            }
            case AEX_IDC_BTN_START:
            {
                aex_start(hwnd);
                break;
            }
            case AEX_IDC_BTN_STOP:
            {
                (void)InterlockedExchange(&g_aex_ctx.cancel, 1);
                aex_set(hwnd, AEX_IDC_ST_STATUS, L"正在停止…");
                break;
            }
            case AEX_IDC_BTN_OPENOUT:
            {
                aex_open_out(hwnd);
                break;
            }
            case AEX_IDC_BTN_ADB:
            {
                aex_browse_adb(hwnd);
                break;
            }
            case AEX_IDC_BTN_OUT:
            {
                aex_browse_dir(hwnd, AEX_IDC_ED_OUT);
                break;
            }
            case AEX_IDC_RD_CUSTOM:
            {
                (void)EnableWindow(GetDlgItem(hwnd, (int)AEX_IDC_ED_START), TRUE);
                (void)EnableWindow(GetDlgItem(hwnd, (int)AEX_IDC_ED_END), TRUE);
                break;
            }
            case AEX_IDC_RD_10M:
            case AEX_IDC_RD_1H:
            case AEX_IDC_RD_TODAY:
            case AEX_IDC_RD_ALL:
            {
                (void)EnableWindow(GetDlgItem(hwnd, (int)AEX_IDC_ED_START), FALSE);
                (void)EnableWindow(GetDlgItem(hwnd, (int)AEX_IDC_ED_END), FALSE);
                break;
            }
            default:
            {
                break;
            }
        }
    }
}

/**
 * @brief   窗口过程
 * @param   hwnd  窗口
 * @param   msg   消息
 * @param   wp    参数1
 * @param   lp    参数2
 * @return  结果
 */
static LRESULT CALLBACK aex_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
        case WM_CREATE:
        {
            g_aex_hwnd = hwnd;
            memset(&g_aex_ctx, 0, sizeof(g_aex_ctx));
            g_aex_result[0] = L'\0';
            aex_create_controls(hwnd);
            aex_load_cfg(hwnd);
            aex_layout(hwnd);
            aex_log_append(hwnd, L"[信息] 就绪: 选择设备 -> 设置时间范围 -> 开始导出");
            aex_refresh_devices(hwnd);
            return 0;
        }
        case WM_SIZE:
        {
            aex_layout(hwnd);
            return 0;
        }
        case WM_GETMINMAXINFO:
        {
            MINMAXINFO *p_mmi = (MINMAXINFO *)lp;

            p_mmi->ptMinTrackSize.x = AEX_MIN_W;
            p_mmi->ptMinTrackSize.y = AEX_MIN_H;
            return 0;
        }
        case AEX_MSG_LOG:
        {
            if (lp != 0) {
                aex_log_append(hwnd, (const wchar_t *)lp);
                (void)HeapFree(GetProcessHeap(), 0u, (LPVOID)lp);
            }
            return 0;
        }
        case AEX_MSG_PROG:
        {
            wchar_t text[96];

            (void)wsprintfW(&text[0], L"导出中… %u/%u", (unsigned int)wp,
                            (unsigned int)lp);
            aex_set(hwnd, AEX_IDC_ST_STATUS, &text[0]);
            return 0;
        }
        case AEX_MSG_PROCS:
        {
            HWND h_cb = GetDlgItem(hwnd, (int)AEX_IDC_CB_PROC);
            wchar_t prev[EXU_PATH_MAX];
            wchar_t line[EXU_PATH_MAX];
            uint32_t count = 0u;
            uint32_t i = 0u;
            uint32_t n = 0u;
            uint8_t had_error = 0u;

            aex_text(hwnd, AEX_IDC_CB_PROC, &prev[0], EXU_PATH_MAX);
            (void)SendMessageW(h_cb, CB_RESETCONTENT, 0u, 0u);
            (void)SendMessageW(h_cb, CB_ADDSTRING, 0u, (LPARAM)L"全部");
            if ((lp != 0) && (((const wchar_t *)lp)[0] == L'!')) {
                const wchar_t *p_mark = (const wchar_t *)lp;
                wchar_t msg[192];

                if (lstrcmpW(p_mark, L"!LOGINFAIL") == 0) {
                    (void)lstrcpynW(&msg[0],
                        L"[错误] 进程发现失败: 设备登录失败, 请检查账号/密码后点 刷新进程", 192u);
                } else if (lstrcmpW(p_mark, L"!NODEV") == 0) {
                    (void)lstrcpynW(&msg[0],
                        L"[错误] 进程发现失败: 未找到该设备, 请点 刷新设备", 192u);
                } else if (aex_wprefix(p_mark, L"!OFFLINE:") != 0u) {
                    (void)wsprintfW(&msg[0],
                        L"[错误] 进程发现失败: 设备状态 %s(离线), 请检查USB连接后点 刷新设备",
                        &p_mark[9]);
                } else {
                    (void)lstrcpynW(&msg[0], L"[错误] 进程发现失败", 192u);
                }
                aex_log_append(hwnd, &msg[0]);
                (void)HeapFree(GetProcessHeap(), 0u, (LPVOID)lp);
                lp = 0;
                had_error = 1u;
            }
            if (lp != 0) {
                const wchar_t *p = (const wchar_t *)lp;

                while ((p[i] != L'\0') && (count < 64u)) {
                    n = 0u;
                    while ((p[i] != L'\0') && (p[i] != L'\n') && (n < (EXU_PATH_MAX - 1u))) {
                        line[n] = p[i];
                        n++;
                        i++;
                    }
                    line[n] = L'\0';
                    if (p[i] == L'\n') {
                        i++;
                    }
                    if (n > 0u) {
                        wchar_t item_log[EXU_PATH_MAX + 32u];

                        (void)SendMessageW(h_cb, CB_ADDSTRING, 0u, (LPARAM)&line[0]);
                        (void)wsprintfW(&item_log[0], L"[信息] 进程目录: %s", &line[0]);
                        aex_log_append(hwnd, &item_log[0]);
                        count++;
                    }
                }
                (void)HeapFree(GetProcessHeap(), 0u, (LPVOID)lp);
            }
            /* 恢复原选择; 原值不在候选内则保留为自定义文本 */
            {
                LRESULT sel = (LRESULT)SendMessageW(h_cb, CB_FINDSTRINGEXACT,
                                                    (WPARAM)-1, (LPARAM)&prev[0]);

                if (sel >= 0) {
                    (void)SendMessageW(h_cb, CB_SETCURSEL, (WPARAM)sel, 0u);
                } else {
                    SetWindowTextW(h_cb, &prev[0]);
                }
            }
            {
                wchar_t msg[128];

                if ((count == 0u) && (had_error == 0u)) {
                    (void)lstrcpynW(&msg[0],
                        L"[警告] 未发现 *.exe 进程目录(检查日志路径或点 刷新进程)",
                        128u);
                } else {
                    (void)wsprintfW(&msg[0], L"[信息] 已发现进程目录 %u 个",
                                    (unsigned int)count);
                }
                aex_log_append(hwnd, &msg[0]);
            }
            return 0;
        }
        case AEX_MSG_DONE:
        {
            if (g_aex_ctx.h_thread != NULL) {
                (void)WaitForSingleObject(g_aex_ctx.h_thread, 3000u);
                (void)CloseHandle(g_aex_ctx.h_thread);
                g_aex_ctx.h_thread = NULL;
            }
            aex_save_cfg(hwnd);
            aex_on_done(hwnd, (int32_t)wp, (wchar_t *)lp);
            return 0;
        }
        case WM_ACTIVATE:
        {
            if (LOWORD(wp) != WA_INACTIVE) {
                (void)SetWindowPos(hwnd, HWND_TOP, 0, 0, 0, 0,
                                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            }
            return 0;
        }
        case WM_COMMAND:
        {
            aex_on_command(hwnd, (uint32_t)LOWORD(wp), (uint32_t)HIWORD(wp));
            return 0;
        }
        case WM_DESTROY:
        {
            aex_save_cfg(hwnd);
            if (g_aex_ctx.h_thread != NULL) {
                (void)InterlockedExchange(&g_aex_ctx.cancel, 1);
                (void)WaitForSingleObject(g_aex_ctx.h_thread, 5000u);
                (void)CloseHandle(g_aex_ctx.h_thread);
                g_aex_ctx.h_thread = NULL;
            }
            g_aex_hwnd = NULL;
            if (g_aex_standalone != 0u) {
                PostQuitMessage(0);
            }
            return 0;
        }
        default:
        {
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
    }
}

/* -------------------------------------------------------------------------- */
/*  外部函数                                                                   */
/* -------------------------------------------------------------------------- */

void tool_adbexport_open(HINSTANCE h_inst, HWND h_owner)
{
    WNDCLASSW wc;
    HWND h_wnd = NULL;

    (void)h_owner;
    if (g_aex_class_ready == 0u) {
        (void)InitCommonControls();
        memset(&wc, 0, sizeof(wc));
        wc.style = (UINT)(CS_HREDRAW | CS_VREDRAW);
        wc.lpfnWndProc = aex_wnd_proc;
        wc.hInstance = h_inst;
        wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        wc.lpszClassName = AEX_CLASS_NAME;
        (void)RegisterClassW(&wc);
        g_aex_class_ready = 1u;
    }
    g_aex_instance = h_inst;
    g_aex_standalone = (h_owner == NULL) ? 1u : 0u;
    aex_ini_init();

    h_wnd = CreateWindowW(AEX_CLASS_NAME, AEX_WND_TITLE,
                          (WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN),
                          CW_USEDEFAULT, CW_USEDEFAULT, AEX_WND_W, AEX_WND_H,
                          NULL, NULL, h_inst, NULL);
    if (h_wnd != NULL) {
        ShowWindow(h_wnd, SW_SHOWNORMAL);
        UpdateWindow(h_wnd);
    }
}
