/**
 * @file    gb32960.c
 * @author  herongshun
 * @date    2026-11-20
 * @brief   GB/T 32960.3-2025 协议解析核心实现
 *          帧结构: 起始符(2) 命令(1) 应答(1) VIN(17) 加密(1) 长度(2) 数据单元(N) 校验(1)
 *          校验: BCC异或(从命令标识到数据单元末尾)
 *          解析直接产出缩进文本报告; 有符号64位定点换算(支持负值偏移);
 *          全程边界检查, 截断时优雅标注
 */

#include <windows.h>
#include <stdint.h>
#include <string.h>
#include "gb32960.h"

/* -------------------------------------------------------------------------- */
/*  宏定义: 帧结构与解析参数                                                   */
/* -------------------------------------------------------------------------- */
#define GB_HDR_LEN          24u     /**< 帧头长度(不含校验码) */
#define GB_VIN_LEN          17u     /**< VIN长度 */
#define GB_LINE_MAX         512u    /**< 单行格式化缓冲宽字符容量 */
#define GB_LIST_MAX         64u     /**< 列表条目上限(电机/电池包/探针等) */

/* -------------------------------------------------------------------------- */
/*  内部类型                                                                    */
/* -------------------------------------------------------------------------- */

/** 输出上下文(节点树写口) */
typedef struct GB_OUT_TAG
{
    GB32960_NODE_T *p_nodes;    /**< 节点数组 */
    uint32_t cap;               /**< 容量 */
    uint32_t count;             /**< 已写节点数 */
    uint32_t frames;            /**< 成功帧计数 */
} GB_OUT_T;

/** 解析游标(带边界保护) */
typedef struct GB_CUR_TAG
{
    const uint8_t *p_data;  /**< 数据指针 */
    uint32_t len;           /**< 总长 */
    uint32_t off;           /**< 当前偏移 */
    uint8_t truncated;      /**< 截断标志 */
    uint8_t ver2016;        /**< 1=2016版(2323起始); 0=2025版 */
} GB_CUR_T;

/** 状态枚举项(状态型字段取值->含义) */
typedef struct GB_ENUM_TAG
{
    uint8_t        val;     /**< 枚举值 */
    const wchar_t *p_desc;  /**< 含义文本 */
} GB_ENUM_T;

/* -------------------------------------------------------------------------- */
/*  模块内部全局变量                                                           */
/* -------------------------------------------------------------------------- */

/* 兼容文本接口的内部节点/字节缓冲(单线程UI调用, 非线程安全) */
static GB32960_NODE_T g_gb_nodes[GB32960_NODE_MAX];    /**< 文本接口节点缓冲 */
static uint8_t g_gb_bytes[GB32960_FRAME_MAX];          /**< 文本接口字节缓冲 */

/* -------------------------------------------------------------------------- */
/*  内部私有函数: 输出辅助                                                     */
/* -------------------------------------------------------------------------- */

/**
 * @brief   追加一个结果节点(深度+行文本; 容量满则静默截断)
 * @param   p_ctx  输出上下文
 * @param   indent 树深度/缩进层级(0=根)
 * @param   p_text 行文本(已格式化)
 * @return  无
 */
static void out_line(GB_OUT_T *p_ctx, uint32_t indent, const wchar_t *p_text)
{
    GB32960_NODE_T *p_node = NULL;

    if (p_ctx->count >= p_ctx->cap) {
        return;   /* 节点容量满: 截断 */
    }
    p_node = &p_ctx->p_nodes[p_ctx->count];
    memset(p_node, 0, sizeof(GB32960_NODE_T));
    p_node->depth = (uint8_t)((indent > 255u) ? 255u : indent);
    p_node->flags = 0u;
    (void)lstrcpynW(&p_node->text[0], p_text, (int)GB32960_NODE_TEXT_WCHAR);
    p_ctx->count++;
}

/**
 * @brief   把刚写入的节点标记为帧标题行(记录切分依据)
 * @param   p_ctx 输出上下文
 * @return  无
 */
static void out_mark_frame(GB_OUT_T *p_ctx)
{
    if ((p_ctx->count > 0u) && (p_ctx->count <= p_ctx->cap)) {
        p_ctx->p_nodes[p_ctx->count - 1u].flags |= GB32960_NODE_FLAG_FRAME;
    }
}

/* -------------------------------------------------------------------------- */
/*  内部私有函数: 状态枚举与含义输出(GB/T 32960.3-2016/2025)                  */
/* -------------------------------------------------------------------------- */

/** 车辆状态(两版表一致) */
static const GB_ENUM_T g_gb_enum_vehicle_status[] =
{
    {0x01u, L"车辆启动状态"}, {0x02u, L"熄火"}, {0x03u, L"其他状态"},
    {0xFEu, L"异常"}, {0xFFu, L"无效"}
};

/** 充电状态(两版表一致) */
static const GB_ENUM_T g_gb_enum_charge_status[] =
{
    {0x01u, L"停车充电"}, {0x02u, L"行驶充电"}, {0x03u, L"未充电状态"},
    {0x04u, L"充电完成"}, {0xFEu, L"异常"}, {0xFFu, L"无效"}
};

/** 运行模式(两版表一致) */
static const GB_ENUM_T g_gb_enum_run_mode[] =
{
    {0x01u, L"纯电"}, {0x02u, L"混动"}, {0x03u, L"燃油"},
    {0xFEu, L"异常"}, {0xFFu, L"无效"}
};

/** DC-DC状态(整车/燃料电池, 两版表一致) */
static const GB_ENUM_T g_gb_enum_dcdc_status[] =
{
    {0x01u, L"工作"}, {0x02u, L"断开"}, {0xFEu, L"异常"}, {0xFFu, L"无效"}
};

/** 驱动电机状态(两版表一致) */
static const GB_ENUM_T g_gb_enum_motor_status[] =
{
    {0x01u, L"耗电"}, {0x02u, L"发电"}, {0x03u, L"关闭状态"},
    {0x04u, L"准备状态"}, {0xFEu, L"异常"}, {0xFFu, L"无效"}
};

/** 发动机状态(2016表13; 2025已删除该字段) */
static const GB_ENUM_T g_gb_enum_engine_status[] =
{
    {0x01u, L"启动状态"}, {0x02u, L"关闭状态"}, {0xFEu, L"异常"}, {0xFFu, L"无效"}
};

/** 坐标系(2016无该字段) */
static const GB_ENUM_T g_gb_enum_coord_sys[] =
{
    {0x01u, L"WGS84坐标系"}, {0x02u, L"GCJ02坐标系"}, {0x03u, L"其他坐标系"}
};

/** 挡位编码(附录A.1, 低4位) */
static const wchar_t *const g_gb_gear_codes[16u] =
{
    L"空挡", L"1挡", L"2挡", L"3挡", L"4挡", L"5挡", L"6挡", L"未知挡位",
    L"未知挡位", L"未知挡位", L"未知挡位", L"未知挡位", L"未知挡位",
    L"倒挡", L"自动D挡", L"停车P挡"
};

/**
 * @brief   状态枚举查含义
 * @param   p_table 枚举表
 * @param   count   表项数
 * @param   val     取值
 * @return  含义文本; 未定义返回NULL
 */
static const wchar_t *enum_desc(const GB_ENUM_T *p_table, uint32_t count, uint8_t val)
{
    uint32_t i = 0u;

    for (i = 0u; i < count; i++) {
        if (p_table[i].val == val) {
            return p_table[i].p_desc;
        }
    }

    return NULL;
}

/**
 * @brief   输出状态型字段: "名称: 0xVV (含义)"
 * @param   p_ctx   输出上下文
 * @param   indent  缩进
 * @param   p_name  字段名
 * @param   val     取值
 * @param   p_table 枚举表
 * @param   count   表项数
 * @return  无
 */
static void out_enum(GB_OUT_T *p_ctx, uint32_t indent, const wchar_t *p_name,
                     uint8_t val, const GB_ENUM_T *p_table, uint32_t count)
{
    wchar_t line[GB_LINE_MAX];
    const wchar_t *p_desc = enum_desc(p_table, count, val);

    if (p_desc != NULL) {
        (void)wsprintfW(line, L"%s: 0x%02X (%s)", p_name, (unsigned int)val, p_desc);
    } else {
        (void)wsprintfW(line, L"%s: 0x%02X (未定义取值)", p_name, (unsigned int)val);
    }
    out_line(p_ctx, indent, line);
}

/**
 * @brief   输出挡位: 低4位挡位码 + bit7有效位 + bit5驱动力 + bit4制动力
 * @param   p_ctx  输出上下文
 * @param   indent 缩进
 * @param   gear   挡位字节
 * @return  无
 */
static void out_gear(GB_OUT_T *p_ctx, uint32_t indent, uint8_t gear)
{
    wchar_t line[GB_LINE_MAX];
    wchar_t desc[128];
    const wchar_t *p_code = g_gb_gear_codes[gear & 0x0Fu];

    (void)wsprintfW(&desc[0], L"%s, %s, %s, %s", p_code,
                    ((gear & 0x80u) != 0u) ? L"挡位无效" : L"挡位有效",
                    ((gear & 0x20u) != 0u) ? L"有驱动力" : L"无驱动力",
                    ((gear & 0x10u) != 0u) ? L"有制动力" : L"无制动力");
    (void)wsprintfW(line, L"挡位: 0x%02X (%s)", (unsigned int)gear, &desc[0]);
    out_line(p_ctx, indent, line);
}

/**
 * @brief   输出最高报警等级(0无故障/1~3级/4热事件(2025)/FE异常/FF无效)
 * @param   p_ctx  输出上下文
 * @param   indent 缩进
 * @param   level  等级值
 * @return  无
 */
static void out_alarm_level(GB_OUT_T *p_ctx, uint32_t indent, uint8_t level)
{
    wchar_t line[GB_LINE_MAX];
    const wchar_t *p_desc = NULL;

    switch (level)
    {
        case 0x00u: p_desc = L"无故障"; break;
        case 0x01u: p_desc = L"1级故障: 不影响车辆正常行驶"; break;
        case 0x02u: p_desc = L"2级故障: 影响车辆性能, 需驾驶员限制行驶"; break;
        case 0x03u: p_desc = L"3级故障: 驾驶员应立即停车处理或请求救援"; break;
        case 0x04u: p_desc = L"4级故障(热事件, 2025版): 按GB 38031热事件报警信号"; break;
        case 0xFEu: p_desc = L"异常"; break;
        case 0xFFu: p_desc = L"无效"; break;
        default: p_desc = L"未定义等级"; break;
    }
    (void)wsprintfW(line, L"最高报警等级: %u (%s)", (unsigned int)level, p_desc);
    out_line(p_ctx, indent, line);
}

/* -------------------------------------------------------------------------- */
/*  内部私有函数: 读取辅助(边界保护)                                           */
/* -------------------------------------------------------------------------- */

/**
 * @brief   读1字节(越界置截断标志并返回0)
 * @param   p_cur 游标
 * @return  字节值
 */
static uint8_t rd_u8(GB_CUR_T *p_cur)
{
    if (p_cur->off >= p_cur->len) {
        p_cur->truncated = 1u;
        return 0u;
    }
    p_cur->off++;
    return p_cur->p_data[p_cur->off - 1u];
}

/**
 * @brief   读2字节大端(越界保护)
 * @param   p_cur 游标
 * @return  WORD值
 */
static uint16_t rd_u16(GB_CUR_T *p_cur)
{
    uint16_t hi = (uint16_t)rd_u8(p_cur);
    uint16_t lo = (uint16_t)rd_u8(p_cur);

    return (uint16_t)((hi << 8) | lo);
}

/**
 * @brief   读4字节大端(越界保护)
 * @param   p_cur 游标
 * @return  DWORD值
 */
static uint32_t rd_u32(GB_CUR_T *p_cur)
{
    uint32_t b0 = (uint32_t)rd_u8(p_cur);
    uint32_t b1 = (uint32_t)rd_u8(p_cur);
    uint32_t b2 = (uint32_t)rd_u8(p_cur);
    uint32_t b3 = (uint32_t)rd_u8(p_cur);

    return (b0 << 24) | (b1 << 16) | (b2 << 8) | b3;
}

/**
 * @brief   读N字节转宽字符串(ASCII, 不可打印转'.')
 * @param   p_cur 游标
 * @param   p_out 输出缓冲
 * @param   max   容量
 * @param   n     读取字节数
 * @return  无
 */
static void rd_str(GB_CUR_T *p_cur, wchar_t *p_out, uint32_t max, uint32_t n)
{
    uint32_t i = 0u;

    memset(p_out, 0, max * sizeof(wchar_t));
    for (i = 0u; i < n; i++) {
        uint8_t ch = rd_u8(p_cur);

        if (i < (max - 1u)) {
            p_out[i] = ((ch >= 0x20u) && (ch < 0x7Fu)) ? (wchar_t)ch : L'.';
        }
    }
}

/* -------------------------------------------------------------------------- */
/*  内部私有函数: 数值格式化(64位有符号定点, 支持负偏移)                       */
/* -------------------------------------------------------------------------- */

/**
 * @brief   64位有符号转十进制宽字符串(wsprintfW不支持64位)
 * @param   p_out [out] 输出缓冲(至少24宽字符)
 * @param   v     数值
 * @return  无
 */
static void w_i64(wchar_t *p_out, int64_t v)
{
    wchar_t tmp[24u];
    uint32_t i = 0u;
    uint64_t mag = 0u;

    memset(&tmp[0], 0, sizeof(tmp));
    if (v < 0) {
        mag = (uint64_t)(-v);
    } else {
        mag = (uint64_t)v;
    }
    do {
        tmp[i] = (wchar_t)(L'0' + (wchar_t)(mag % 10u));
        i++;
        mag /= 10u;
    } while (mag != 0u);
    {
        uint32_t j = 0u;

        if (v < 0) {
            p_out[j] = L'-';
            j++;
        }
        while (i > 0u) {
            i--;
            p_out[j] = tmp[i];
            j++;
        }
        p_out[j] = L'\0';
    }
}

/**
 * @brief   小数部分手工补零(避免wsprintfW不支持'*'宽度)
 * @param   p_frac [out] 输出缓冲(至少8宽字符)
 * @param   frac_scaled 已换算的小数整数
 * @param   digits 目标位数(1~6)
 * @return  无
 */
static void fmt_frac_pad(wchar_t *p_frac, uint32_t frac_scaled, uint32_t digits)
{
    wchar_t tmp[12u];
    uint32_t len = 0u;
    uint32_t i = 0u;

    memset(&tmp[0], 0, sizeof(tmp));
    len = (uint32_t)wsprintfW(&tmp[0], L"%u", (unsigned int)frac_scaled);
    for (i = 0u; i < digits; i++) {
        p_frac[i] = L'0';
    }
    p_frac[digits] = L'\0';
    if (len <= digits) {
        memcpy(&p_frac[digits - len], &tmp[0], len * sizeof(wchar_t));
    } else {
        /* 超长(不应发生): 截断 */
        memcpy(&p_frac[0], &tmp[0], digits * sizeof(wchar_t));
    }
}

/**
 * @brief   拼接数字字段行: "名称: 原值 (0x..) = 换算值[ 单位]"
 * @param   p_line   [out] 行缓冲
 * @param   p_name   字段名
 * @param   raw      原始WORD值
 * @param   scale_milli 换算系数(千分表示: 100=×0.1, 1000=×1, 1=×0.001)
 * @param   offset   换算偏移(先减, 可为负)
 * @param   digits   小数位数(0~6)
 * @param   p_unit   单位(可为NULL)
 * @return  无
 */
static void fmt_word(wchar_t *p_line, const wchar_t *p_name, uint16_t raw,
                     int32_t scale_milli, int32_t offset, uint32_t digits,
                     const wchar_t *p_unit)
{
    if (raw == 0xFFFFu) {
        (void)wsprintfW(p_line, L"%s: 0xFFFF (无效)", p_name);
        return;
    }
    if (raw == 0xFFFEu) {
        (void)wsprintfW(p_line, L"%s: 0xFFFE (异常)", p_name);
        return;
    }
    {
        int64_t scaled = ((int64_t)(int32_t)raw - (int64_t)offset) * (int64_t)scale_milli;
        int64_t whole = scaled / 1000;
        int32_t frac = (int32_t)(scaled % 1000);
        uint32_t div = 1u;
        uint32_t i = 0u;
        wchar_t wbuf[24u];
        wchar_t fbuf[8u];

        if (frac < 0) {
            frac = -frac;
        }
        for (i = 0u; i < digits; i++) {
            div *= 10u;
        }
        w_i64(&wbuf[0], whole);

        if (digits == 0u) {
            if (p_unit != NULL) {
                (void)wsprintfW(p_line, L"%s: %u (0x%04X) = %s %s", p_name,
                                (unsigned int)raw, (unsigned int)raw, &wbuf[0], p_unit);
            } else {
                (void)wsprintfW(p_line, L"%s: %u (0x%04X) = %s", p_name,
                                (unsigned int)raw, (unsigned int)raw, &wbuf[0]);
            }
        } else {
            fmt_frac_pad(&fbuf[0], ((uint32_t)frac * div) / 1000u, digits);
            if (p_unit != NULL) {
                (void)wsprintfW(p_line, L"%s: %u (0x%04X) = %s.%s %s", p_name,
                                (unsigned int)raw, (unsigned int)raw, &wbuf[0],
                                &fbuf[0], p_unit);
            } else {
                (void)wsprintfW(p_line, L"%s: %u (0x%04X) = %s.%s", p_name,
                                (unsigned int)raw, (unsigned int)raw, &wbuf[0],
                                &fbuf[0]);
            }
        }
    }
}

/**
 * @brief   DWORD字段换算行(里程/转矩类, 64位有符号)
 * @param   p_line   [out] 行缓冲
 * @param   p_name   字段名
 * @param   raw      原始DWORD值
 * @param   scale_milli 换算系数(千分表示)
 * @param   offset   换算偏移
 * @param   digits   小数位数
 * @param   p_unit   单位
 * @return  无
 */
static void fmt_dword(wchar_t *p_line, const wchar_t *p_name, uint32_t raw,
                      int32_t scale_milli, int32_t offset, uint32_t digits,
                      const wchar_t *p_unit)
{
    if (raw == 0xFFFFFFFFu) {
        (void)wsprintfW(p_line, L"%s: 0xFFFFFFFF (无效)", p_name);
        return;
    }
    if (raw == 0xFFFFFFFEu) {
        (void)wsprintfW(p_line, L"%s: 0xFFFFFFFE (异常)", p_name);
        return;
    }
    {
        int64_t scaled = ((int64_t)raw - (int64_t)offset) * (int64_t)scale_milli;
        int64_t whole = scaled / 1000;
        int32_t frac = (int32_t)(scaled % 1000);
        uint32_t div = 1u;
        uint32_t i = 0u;
        wchar_t wbuf[24u];

        if (frac < 0) {
            frac = -frac;
        }
        for (i = 0u; i < digits; i++) {
            div *= 10u;
        }
        w_i64(&wbuf[0], whole);
        if (digits == 0u) {
            (void)wsprintfW(p_line, L"%s: %s %s", p_name, &wbuf[0],
                            (p_unit != NULL) ? p_unit : L"");
        } else {
            wchar_t fbuf[8u];

            fmt_frac_pad(&fbuf[0], ((uint32_t)frac * div) / 1000u, digits);
            (void)wsprintfW(p_line, L"%s: %s.%s %s", p_name, &wbuf[0], &fbuf[0],
                            (p_unit != NULL) ? p_unit : L"");
        }
    }
}

/**
 * @brief   BYTE温度行(偏移-40℃, 特殊值标注)
 * @param   p_line [out] 行缓冲
 * @param   p_name 字段名
 * @param   raw    BYTE原始值
 * @return  无
 */
static void fmt_temp(wchar_t *p_line, const wchar_t *p_name, uint8_t raw)
{
    if (raw == 0xFFu) {
        (void)wsprintfW(p_line, L"%s: 0xFF (无效)", p_name);
        return;
    }
    if (raw == 0xFEu) {
        (void)wsprintfW(p_line, L"%s: 0xFE (异常)", p_name);
        return;
    }
    (void)wsprintfW(p_line, L"%s: %u = %d ℃", p_name, (unsigned int)raw,
                    (int32_t)raw - 40);
}

/* -------------------------------------------------------------------------- */
/*  内部私有函数: 枚举描述                                                     */
/* -------------------------------------------------------------------------- */

/**
 * @brief   命令标识描述
 * @param   v 命令值
 * @return  描述
 */
static const wchar_t *cmd_desc(uint8_t v)
{
    switch (v)
    {
        case 0x01u: return L"车辆登入";
        case 0x02u: return L"实时信息上报";
        case 0x03u: return L"补发信息上报";
        case 0x04u: return L"车辆登出";
        case 0x05u: return L"平台登入";
        case 0x06u: return L"平台登出";
        case 0x07u: return L"心跳";
        case 0x08u: return L"终端校时";
        case 0x09u: return L"激活";
        case 0x0Au: return L"激活应答";
        case 0x0Bu: return L"密钥交换";
        case 0x80u: return L"查询命令";
        case 0x81u: return L"设置命令";
        case 0x82u: return L"控制命令";
        default:    return L"未知";
    }
}

/**
 * @brief   信息类型描述
 * @param   v 类型值
 * @return  描述
 */
static const wchar_t *info_desc(uint8_t v)
{
    switch (v)
    {
        case 0x01u: return L"整车数据";
        case 0x02u: return L"驱动电机数据";
        case 0x03u: return L"燃料电池发动机及车载氢系统数据";
        case 0x04u: return L"发动机数据";
        case 0x05u: return L"车辆位置数据";
        case 0x06u: return L"报警数据";
        case 0x07u: return L"动力蓄电池最小并联单元电压数据";
        case 0x08u: return L"动力蓄电池温度数据";
        case 0x30u: return L"燃料电池电堆数据";
        case 0x31u: return L"超级电容器数据";
        case 0x32u: return L"超级电容器极值数据";
        case 0xFFu: return L"签名数据";
        default:    return L"自定义数据";
    }
}

/**
 * @brief   加密方式描述
 * @param   v 加密值
 * @return  描述
 */
static const wchar_t *enc_desc(uint8_t v)
{
    switch (v)
    {
        case 0x01u: return L"不加密";
        case 0x02u: return L"RSA加密";
        case 0x03u: return L"AES加密";
        case 0x04u: return L"SM2加密";
        case 0x05u: return L"SM4加密";
        case 0xFEu: return L"异常";
        case 0xFFu: return L"无效";
        default:    return L"未知";
    }
}

/**
 * @brief   应答标志描述
 * @param   v 应答值
 * @return  描述
 */
static const wchar_t *resp_desc(uint8_t v)
{
    switch (v)
    {
        case 0x01u: return L"成功";
        case 0x02u: return L"其他错误";
        case 0x03u: return L"VIN重复";
        case 0x04u: return L"VIN不存在";
        case 0x05u: return L"验签错误";
        case 0x06u: return L"数据结构错误";
        case 0x07u: return L"解密错误";
        case 0xFEu: return L"命令包";
        default:    return L"未知";
    }
}

/* -------------------------------------------------------------------------- */
/*  内部私有函数: 信息体解析                                                   */
/* -------------------------------------------------------------------------- */

/**
 * @brief   解析整车数据(0x01)
 * @param   p_cur   游标
 * @param   p_ctx   输出
 * @param   indent  缩进
 * @return  无
 */
static void parse_vehicle(GB_CUR_T *p_cur, GB_OUT_T *p_ctx, uint32_t indent)
{
    wchar_t line[GB_LINE_MAX];
    uint8_t st = rd_u8(p_cur);
    uint8_t chg = rd_u8(p_cur);
    uint8_t mode = rd_u8(p_cur);
    uint16_t speed = rd_u16(p_cur);
    uint32_t mileage = rd_u32(p_cur);
    uint16_t volt = rd_u16(p_cur);
    uint16_t curr = rd_u16(p_cur);
    uint8_t soc = rd_u8(p_cur);
    uint8_t dcdc = rd_u8(p_cur);
    uint8_t gear = rd_u8(p_cur);
    uint16_t ins_res = rd_u16(p_cur);

    out_enum(p_ctx, indent, L"车辆状态", st, &g_gb_enum_vehicle_status[0],
             (uint32_t)(sizeof(g_gb_enum_vehicle_status) / sizeof(GB_ENUM_T)));
    out_enum(p_ctx, indent, L"充电状态", chg, &g_gb_enum_charge_status[0],
             (uint32_t)(sizeof(g_gb_enum_charge_status) / sizeof(GB_ENUM_T)));
    out_enum(p_ctx, indent, L"运行模式", mode, &g_gb_enum_run_mode[0],
             (uint32_t)(sizeof(g_gb_enum_run_mode) / sizeof(GB_ENUM_T)));
    fmt_word(line, L"车速", speed, 100, 0, 1, L"km/h");
    out_line(p_ctx, indent, line);
    fmt_dword(line, L"累计里程", mileage, 100, 0, 1, L"km");
    out_line(p_ctx, indent, line);
    fmt_word(line, L"总电压", volt, 100, 0, 1, L"V");
    out_line(p_ctx, indent, line);
    /* 总电流偏移: 2016版1000A(偏移10000), 2025版3000A(偏移30000) */
    if (p_cur->ver2016 != 0u) {
        fmt_word(line, L"总电流", curr, 100, 10000, 1, L"A");
    } else {
        fmt_word(line, L"总电流", curr, 100, 30000, 1, L"A");
    }
    out_line(p_ctx, indent, line);
    (void)wsprintfW(line, L"SOC: %u%%", (unsigned int)soc);
    out_line(p_ctx, indent, line);
    out_enum(p_ctx, indent, L"DC-DC状态", dcdc, &g_gb_enum_dcdc_status[0],
             (uint32_t)(sizeof(g_gb_enum_dcdc_status) / sizeof(GB_ENUM_T)));
    out_gear(p_ctx, indent, gear);
    fmt_word(line, L"绝缘电阻", ins_res, 1000, 0, 0, L"kΩ");
    out_line(p_ctx, indent, line);
    if (p_cur->ver2016 != 0u) {
        /* 2016修改单(表B.4): 绝缘电阻后为 加速踏板行程值1B + 制动踏板状态1B
           (正文版表9为2字节预留, 布局等长兼容) */
        uint8_t accel = rd_u8(p_cur);
        uint8_t brake = rd_u8(p_cur);

        if (accel == 0xFEu) {
            out_line(p_ctx, indent, L"加速踏板行程值: 0xFE (异常)");
        } else if (accel == 0xFFu) {
            out_line(p_ctx, indent, L"加速踏板行程值: 0xFF (无效)");
        } else {
            (void)wsprintfW(line, L"加速踏板行程值: %u%%", (unsigned int)accel);
            out_line(p_ctx, indent, line);
        }
        if (brake == 0x65u) {
            out_line(p_ctx, indent, L"制动踏板状态: 有效(0x65)");
        } else if (brake == 0xFEu) {
            out_line(p_ctx, indent, L"制动踏板状态: 0xFE (异常)");
        } else if (brake == 0xFFu) {
            out_line(p_ctx, indent, L"制动踏板状态: 0xFF (无效)");
        } else {
            (void)wsprintfW(line, L"制动踏板状态: %u%%", (unsigned int)brake);
            out_line(p_ctx, indent, line);
        }
    }
}

/**
 * @brief   解析驱动电机数据(0x02)
 * @param   p_cur   游标
 * @param   p_ctx   输出
 * @param   indent  缩进
 * @return  无
 */
static void parse_motors(GB_CUR_T *p_cur, GB_OUT_T *p_ctx, uint32_t indent)
{
    wchar_t line[GB_LINE_MAX];
    uint8_t count = rd_u8(p_cur);
    uint32_t i = 0u;

    (void)wsprintfW(line, L"驱动电机个数: %u", (unsigned int)count);
    out_line(p_ctx, indent, line);
    for (i = 0u; (i < count) && (i < GB_LIST_MAX); i++) {
        uint8_t id = rd_u8(p_cur);
        uint8_t st = rd_u8(p_cur);
        uint8_t ctl_temp = rd_u8(p_cur);
        uint16_t speed = rd_u16(p_cur);
        uint16_t motor_temp = 0u;

        (void)wsprintfW(line, L"— 电机%u —", (unsigned int)(i + 1u));
        out_line(p_ctx, indent, line);
        (void)wsprintfW(line, L"电机编号: %u", (unsigned int)id);
        out_line(p_ctx, indent + 1u, line);
        out_enum(p_ctx, indent + 1u, L"电机状态", st, &g_gb_enum_motor_status[0],
                 (uint32_t)(sizeof(g_gb_enum_motor_status) / sizeof(GB_ENUM_T)));
        fmt_temp(line, L"控制器温度", ctl_temp);
        out_line(p_ctx, indent + 1u, line);
        if (p_cur->ver2016 != 0u) {
            /* 2016表11: 转速偏移20000, 转矩WORD偏移2000N·m,
               且带 控制器输入电压2B + 直流母线电流2B */
            uint16_t torque = rd_u16(p_cur);
            uint16_t in_volt = 0u;
            uint16_t bus_curr = 0u;

            fmt_word(line, L"转速", speed, 1000, 20000, 0, L"r/min");
            out_line(p_ctx, indent + 1u, line);
            fmt_word(line, L"转矩", torque, 100, 20000, 1, L"N·m");
            out_line(p_ctx, indent + 1u, line);
            motor_temp = rd_u8(p_cur);
            in_volt = rd_u16(p_cur);
            bus_curr = rd_u16(p_cur);
            fmt_temp(line, L"电机温度", (uint8_t)motor_temp);
            out_line(p_ctx, indent + 1u, line);
            fmt_word(line, L"电机控制器输入电压", in_volt, 100, 0, 1, L"V");
            out_line(p_ctx, indent + 1u, line);
            fmt_word(line, L"电机控制器直流母线电流", bus_curr, 100, 10000, 1, L"A");
            out_line(p_ctx, indent + 1u, line);
        } else {
            /* 2025表: 转速偏移32000, 转矩DWORD偏移20000N·m, 无电压电流字段 */
            uint32_t torque = rd_u32(p_cur);

            fmt_word(line, L"转速", speed, 1000, 32000, 0, L"r/min");
            out_line(p_ctx, indent + 1u, line);
            fmt_dword(line, L"转矩", torque, 100, 200000, 1, L"N·m");
            out_line(p_ctx, indent + 1u, line);
            motor_temp = rd_u8(p_cur);
            fmt_temp(line, L"电机温度", (uint8_t)motor_temp);
            out_line(p_ctx, indent + 1u, line);
        }
    }
}

/**
 * @brief   解析燃料电池数据(0x03)
 * @param   p_cur   游标
 * @param   p_ctx   输出
 * @param   indent  缩进
 * @return  无
 */
static void parse_fuel_cell(GB_CUR_T *p_cur, GB_OUT_T *p_ctx, uint32_t indent)
{
    wchar_t line[GB_LINE_MAX];

    if (p_cur->ver2016 != 0u) {
        /* 2016表12: 电压2 电流2 燃耗率2 探针总数2(WORD) 探针N×1
           氢温2 代号1 氢浓2 代号1 氢压2 代号1 DCDC状态1 */
        uint16_t volt = rd_u16(p_cur);
        uint16_t curr = rd_u16(p_cur);
        uint16_t consume = rd_u16(p_cur);
        uint16_t probe_n = rd_u16(p_cur);
        uint16_t h_temp = 0u;
        uint16_t conc = 0u;
        uint16_t press = 0u;
        uint32_t i = 0u;

        fmt_word(line, L"燃料电池电压", volt, 100, 0, 1, L"V");
        out_line(p_ctx, indent, line);
        fmt_word(line, L"燃料电池电流", curr, 100, 0, 1, L"A");
        out_line(p_ctx, indent, line);
        fmt_word(line, L"燃料消耗率", consume, 10, 0, 2, L"kg/100km");
        out_line(p_ctx, indent, line);
        (void)wsprintfW(line, L"燃料电池温度探针总数: %u", (unsigned int)probe_n);
        out_line(p_ctx, indent, line);
        for (i = 0u; (i < probe_n) && (i < (GB_LIST_MAX * 8u)); i++) {
            uint8_t t = rd_u8(p_cur);
            wchar_t name[32u];

            (void)wsprintfW(&name[0], L"探针%u温度", (unsigned int)(i + 1u));
            fmt_temp(line, &name[0], t);
            out_line(p_ctx, indent + 1u, line);
        }
        h_temp = rd_u16(p_cur);
        fmt_word(line, L"氢系统中最高温度", h_temp, 100, 400, 1, L"℃");
        out_line(p_ctx, indent, line);
        (void)wsprintfW(line, L"最高温度探针代号: %u", (unsigned int)rd_u8(p_cur));
        out_line(p_ctx, indent, line);
        conc = rd_u16(p_cur);
        fmt_word(line, L"氢气最高浓度", conc, 1000, 0, 0, L"mg/kg");
        out_line(p_ctx, indent, line);
        (void)wsprintfW(line, L"最高浓度传感器代号: %u", (unsigned int)rd_u8(p_cur));
        out_line(p_ctx, indent, line);
        press = rd_u16(p_cur);
        fmt_word(line, L"氢气最高压力", press, 100, 0, 1, L"MPa");
        out_line(p_ctx, indent, line);
        (void)wsprintfW(line, L"最高压力传感器代号: %u", (unsigned int)rd_u8(p_cur));
        out_line(p_ctx, indent, line);
        out_enum(p_ctx, indent, L"高压DC/DC状态", rd_u8(p_cur),
                 &g_gb_enum_dcdc_status[0],
                 (uint32_t)(sizeof(g_gb_enum_dcdc_status) / sizeof(GB_ENUM_T)));
        return;
    }

    /* 2025表(燃料电池发动机及车载氢系统): 氢温2 探针1 氢浓2 传感1
       氢压2 传感1 DCDC1 剩余氢量1 控温1 */
    {
        uint16_t temp = rd_u16(p_cur);
        uint8_t probe = rd_u8(p_cur);
        uint16_t conc = rd_u16(p_cur);
        uint8_t sensor = rd_u8(p_cur);
        uint16_t press = rd_u16(p_cur);
        uint8_t press_sensor = rd_u8(p_cur);
        uint8_t dcdc = rd_u8(p_cur);
        uint8_t remain = rd_u8(p_cur);
        uint8_t ctl_temp = rd_u8(p_cur);

        fmt_word(line, L"氢系统最高温度", temp, 100, 400, 1, L"℃");
        out_line(p_ctx, indent, line);
        (void)wsprintfW(line, L"最高温度探针序号: %u", (unsigned int)probe);
        out_line(p_ctx, indent, line);
        if (conc == 0xFFFFu) {
            out_line(p_ctx, indent, L"氢气最高浓度: 0xFFFF (无效)");
        } else if (conc == 0xFFFEu) {
            out_line(p_ctx, indent, L"氢气最高浓度: 0xFFFE (异常)");
        } else {
            (void)wsprintfW(line, L"氢气最高浓度: %u = %u.%04u %%", (unsigned int)conc,
                            (unsigned int)(conc / 10000u), (unsigned int)(conc % 10000u));
            out_line(p_ctx, indent, line);
        }
        (void)wsprintfW(line, L"最高浓度传感器序号: %u", (unsigned int)sensor);
        out_line(p_ctx, indent, line);
        fmt_word(line, L"氢气最高压力", press, 100, 0, 1, L"MPa");
        out_line(p_ctx, indent, line);
        (void)wsprintfW(line, L"最高压力传感器序号: %u", (unsigned int)press_sensor);
        out_line(p_ctx, indent, line);
        out_enum(p_ctx, indent, L"DC-DC状态", dcdc, &g_gb_enum_dcdc_status[0],
                 (uint32_t)(sizeof(g_gb_enum_dcdc_status) / sizeof(GB_ENUM_T)));
        if (remain == 0xFEu) {
            out_line(p_ctx, indent, L"剩余氢量: 0xFE (异常)");
        } else if (remain == 0xFFu) {
            out_line(p_ctx, indent, L"剩余氢量: 0xFF (无效)");
        } else {
            (void)wsprintfW(line, L"剩余氢量: %u%%", (unsigned int)remain);
            out_line(p_ctx, indent, line);
        }
        fmt_temp(line, L"DC-DC控制器温度", ctl_temp);
        out_line(p_ctx, indent, line);
    }
}

/**
 * @brief   解析发动机数据(0x04)
 * @param   p_cur   游标
 * @param   p_ctx   输出
 * @param   indent  缩进
 * @return  无
 */
static void parse_engine(GB_CUR_T *p_cur, GB_OUT_T *p_ctx, uint32_t indent)
{
    wchar_t line[GB_LINE_MAX];

    if (p_cur->ver2016 != 0u) {
        /* 2016表13: 状态1 曲轴转速2 燃料消耗率2 */
        uint8_t st = rd_u8(p_cur);
        uint16_t speed = rd_u16(p_cur);
        uint16_t consume = rd_u16(p_cur);

        out_enum(p_ctx, indent, L"发动机状态", st, &g_gb_enum_engine_status[0],
                 (uint32_t)(sizeof(g_gb_enum_engine_status) / sizeof(GB_ENUM_T)));
        (void)wsprintfW(line, L"曲轴转速: %u r/min", (unsigned int)speed);
        out_line(p_ctx, indent, line);
        fmt_word(line, L"燃料消耗率", consume, 10, 0, 2, L"L/100km");
        out_line(p_ctx, indent, line);
        return;
    }

    /* 2025表: 仅曲轴转速2 */
    {
        uint16_t speed = rd_u16(p_cur);

        (void)wsprintfW(line, L"曲轴转速: %u r/min", (unsigned int)speed);
        out_line(p_ctx, indent, line);
    }
}

/**
 * @brief   解析车辆位置数据(0x05)
 * @param   p_cur   游标
 * @param   p_ctx   输出
 * @param   indent  缩进
 * @return  无
 */
static void parse_location(GB_CUR_T *p_cur, GB_OUT_T *p_ctx, uint32_t indent)
{
    wchar_t line[GB_LINE_MAX];
    uint8_t status = rd_u8(p_cur);
    uint8_t coord = 0u;
    uint32_t lon = 0u;
    uint32_t lat = 0u;
    const wchar_t *valid = ((status & 0x01u) == 0u) ? L"有效" : L"无效";
    const wchar_t *ns = ((status & 0x02u) != 0u) ? L"南纬" : L"北纬";
    const wchar_t *ew = ((status & 0x04u) != 0u) ? L"西经" : L"东经";

    (void)wsprintfW(line, L"定位状态: 0x%02X (%s, %s, %s)",
                    (unsigned int)status, valid, ns, ew);
    out_line(p_ctx, indent, line);
    if (p_cur->ver2016 == 0u) {
        /* 2025表: 定位状态后多1字节坐标系; 2016表14无此字段 */
        coord = rd_u8(p_cur);
        out_enum(p_ctx, indent, L"坐标系", coord, &g_gb_enum_coord_sys[0],
                 (uint32_t)(sizeof(g_gb_enum_coord_sys) / sizeof(GB_ENUM_T)));
    }
    lon = rd_u32(p_cur);
    lat = rd_u32(p_cur);
    if (lon == 0xFFFFFFFFu) {
        out_line(p_ctx, indent, L"经度: 0xFFFFFFFF (无效)");
    } else if (lon == 0xFFFFFFFEu) {
        out_line(p_ctx, indent, L"经度: 0xFFFFFFFE (异常)");
    } else {
        (void)wsprintfW(line, L"经度: %u.%06u°", (unsigned int)(lon / 1000000u),
                        (unsigned int)(lon % 1000000u));
        out_line(p_ctx, indent, line);
    }
    if (lat == 0xFFFFFFFFu) {
        out_line(p_ctx, indent, L"纬度: 0xFFFFFFFF (无效)");
    } else if (lat == 0xFFFFFFFEu) {
        out_line(p_ctx, indent, L"纬度: 0xFFFFFFFE (异常)");
    } else {
        (void)wsprintfW(line, L"纬度: %u.%06u°", (unsigned int)(lat / 1000000u),
                        (unsigned int)(lat % 1000000u));
        out_line(p_ctx, indent, line);
    }
}

/**
 * @brief   解析报警数据(0x06)
 * @param   p_cur   游标
 * @param   p_ctx   输出
 * @param   indent  缩进
 * @return  无
 */
static void parse_alarm(GB_CUR_T *p_cur, GB_OUT_T *p_ctx, uint32_t indent)
{
    static const wchar_t *const alarm_names_2025[28u] =
    {
        L"温度差异报警", L"电池高温报警", L"储能装置过压报警", L"储能装置欠压报警",
        L"SOC低报警", L"单体过压报警", L"单体欠压报警", L"SOC过高报警",
        L"SOC跳变报警", L"储能系统不匹配报警", L"单体一致性差报警", L"绝缘电阻失效报警",
        L"DC-DC温度报警", L"制动系统报警", L"DC-DC状态报警", L"电机控制器温度报警",
        L"高压互锁状态报警", L"驱动电机温度报警", L"储能装置过充报警", L"驱动电机超速报警",
        L"驱动电机过流报警", L"超级电容过温报警", L"超级电容过压报警", L"储能装置热事件报警",
        L"氢气泄漏异常报警", L"氢系统压力异常报警", L"氢系统温度异常报警", L"燃料电池电堆超温报警"
    };
    static const wchar_t *const alarm_names_2016[19u] =
    {
        L"温度差异报警", L"电池高温报警", L"车载储能装置过压报警", L"车载储能装置欠压报警",
        L"SOC低报警", L"单体电池过压报警", L"单体电池欠压报警", L"SOC过高报警",
        L"SOC跳变报警", L"可充电储能系统不匹配报警", L"电池单体一致性差报警", L"绝缘报警",
        L"DC-DC温度报警", L"制动系统报警", L"DC-DC状态报警", L"驱动电机控制器温度报警",
        L"高压互锁状态报警", L"驱动电机温度报警", L"车载储能装置过充报警"
    };
    wchar_t line[GB_LINE_MAX];
    uint8_t level = rd_u8(p_cur);
    uint32_t flags = rd_u32(p_cur);
    uint32_t i = 0u;
    uint32_t bit = 0u;
    uint32_t alarm_cnt = 0u;
    uint32_t name_max = (p_cur->ver2016 != 0u) ? 19u : 28u;

    out_alarm_level(p_ctx, indent, level);
    (void)wsprintfW(line, L"通用报警标志: 0x%08X", (unsigned int)flags);
    out_line(p_ctx, indent, line);
    for (bit = 0u; bit < name_max; bit++) {
        const wchar_t *p_name = (p_cur->ver2016 != 0u) ? alarm_names_2016[bit]
                                                       : alarm_names_2025[bit];

        if (((flags >> bit) & 0x01u) != 0u) {
            (void)wsprintfW(line, L"▲ [bit%u] %s", (unsigned int)bit, p_name);
            out_line(p_ctx, indent + 1u, line);
            alarm_cnt++;
        }
    }
    if (alarm_cnt == 0u) {
        out_line(p_ctx, indent + 1u, L"(无通用报警)");
    }
    /* 注意: 各故障总数与其代码列表是"计数+列表"逐段交错排列,
       不是4个计数连排(计数非0时连排读取会整体错位) */
    {
        uint8_t batt_n = rd_u8(p_cur);

        (void)wsprintfW(line, L"可充电储能装置故障数: %u", (unsigned int)batt_n);
        out_line(p_ctx, indent, line);
        for (i = 0u; (i < batt_n) && (i < GB_LIST_MAX); i++) {
            (void)wsprintfW(line, L"故障码%u: 0x%08X", (unsigned int)(i + 1u),
                            (unsigned int)rd_u32(p_cur));
            out_line(p_ctx, indent + 1u, line);
        }
    }
    {
        uint8_t motor_n = rd_u8(p_cur);

        (void)wsprintfW(line, L"驱动电机故障数: %u", (unsigned int)motor_n);
        out_line(p_ctx, indent, line);
        for (i = 0u; (i < motor_n) && (i < GB_LIST_MAX); i++) {
            (void)wsprintfW(line, L"故障码%u: 0x%08X", (unsigned int)(i + 1u),
                            (unsigned int)rd_u32(p_cur));
            out_line(p_ctx, indent + 1u, line);
        }
    }
    {
        uint8_t eng_n = rd_u8(p_cur);

        (void)wsprintfW(line, L"发动机故障数: %u", (unsigned int)eng_n);
        out_line(p_ctx, indent, line);
        for (i = 0u; (i < eng_n) && (i < GB_LIST_MAX); i++) {
            (void)wsprintfW(line, L"故障码%u: 0x%08X", (unsigned int)(i + 1u),
                            (unsigned int)rd_u32(p_cur));
            out_line(p_ctx, indent + 1u, line);
        }
    }
    {
        uint8_t other_n = rd_u8(p_cur);

        (void)wsprintfW(line, L"其他故障数: %u", (unsigned int)other_n);
        out_line(p_ctx, indent, line);
        for (i = 0u; (i < other_n) && (i < GB_LIST_MAX); i++) {
            (void)wsprintfW(line, L"故障码%u: 0x%08X", (unsigned int)(i + 1u),
                            (unsigned int)rd_u32(p_cur));
            out_line(p_ctx, indent + 1u, line);
        }
    }
    if (p_cur->ver2016 == 0u) {
        /* 2025表23: 报警尾段多 通用报警故障总数N5 + 2×N5(位序号+等级);
           2016表17到其他故障列表为止 */
        uint8_t general_n = rd_u8(p_cur);

        (void)wsprintfW(line, L"通用报警故障数: %u", (unsigned int)general_n);
        out_line(p_ctx, indent, line);
        for (i = 0u; (i < general_n) && (i < GB_LIST_MAX); i++) {
            uint8_t idx = rd_u8(p_cur);
            uint8_t lv = rd_u8(p_cur);

            (void)wsprintfW(line, L"[bit%u] 等级%u", (unsigned int)idx, (unsigned int)lv);
            out_line(p_ctx, indent + 1u, line);
        }
    }
}

/**
 * @brief   解析极值数据(2016版 0x06, 表16: 12字节定长)
 * @param   p_cur   游标
 * @param   p_ctx   输出
 * @param   indent  缩进
 * @return  无
 */
static void parse_extreme(GB_CUR_T *p_cur, GB_OUT_T *p_ctx, uint32_t indent)
{
    wchar_t line[GB_LINE_MAX];
    uint8_t hv_sys = rd_u8(p_cur);
    uint8_t hv_cell = rd_u8(p_cur);
    uint16_t hv_val = rd_u16(p_cur);
    uint8_t lv_sys = rd_u8(p_cur);
    uint8_t lv_cell = rd_u8(p_cur);
    uint16_t lv_val = rd_u16(p_cur);
    uint8_t ht_sys = rd_u8(p_cur);
    uint8_t ht_probe = rd_u8(p_cur);
    uint8_t ht_val = rd_u8(p_cur);
    uint8_t lt_sys = rd_u8(p_cur);
    uint8_t lt_probe = rd_u8(p_cur);
    uint8_t lt_val = rd_u8(p_cur);

    (void)wsprintfW(line, L"最高电压电池子系统号: %u  单体代号: %u",
                    (unsigned int)hv_sys, (unsigned int)hv_cell);
    out_line(p_ctx, indent, line);
    fmt_word(line, L"电池单体电压最高值", hv_val, 1, 0, 3, L"V");
    out_line(p_ctx, indent, line);
    (void)wsprintfW(line, L"最低电压电池子系统号: %u  单体代号: %u",
                    (unsigned int)lv_sys, (unsigned int)lv_cell);
    out_line(p_ctx, indent, line);
    fmt_word(line, L"电池单体电压最低值", lv_val, 1, 0, 3, L"V");
    out_line(p_ctx, indent, line);
    (void)wsprintfW(line, L"最高温度子系统号: %u  探针序号: %u",
                    (unsigned int)ht_sys, (unsigned int)ht_probe);
    out_line(p_ctx, indent, line);
    fmt_temp(line, L"最高温度值", ht_val);
    out_line(p_ctx, indent, line);
    (void)wsprintfW(line, L"最低温度子系统号: %u  探针序号: %u",
                    (unsigned int)lt_sys, (unsigned int)lt_probe);
    out_line(p_ctx, indent, line);
    fmt_temp(line, L"最低温度值", lt_val);
    out_line(p_ctx, indent, line);
}

/**
 * @brief   解析可充电储能装置电压数据(2016修改单 0x08, 表B.5/B.6)
 *          子系统个数1 + 每子系统: 子系统号1 装置电压2 装置电流2(偏移1000A)
 *          单体电池总数2(WORD) 本帧起始电池序号2 本帧单体电池总数1(BYTE)
 *          单体电池电压2×m(0.001V); 单体超200拆多帧传输
 * @param   p_cur   游标
 * @param   p_ctx   输出
 * @param   indent  缩进
 * @return  无
 */
static void parse_batt_volt16(GB_CUR_T *p_cur, GB_OUT_T *p_ctx, uint32_t indent)
{
    wchar_t line[GB_LINE_MAX];
    uint8_t sub_n = rd_u8(p_cur);
    uint32_t i = 0u;
    uint32_t j = 0u;

    (void)wsprintfW(line, L"可充电储能子系统个数: %u", (unsigned int)sub_n);
    out_line(p_ctx, indent, line);
    for (i = 0u; (i < sub_n) && (i < GB_LIST_MAX); i++) {
        uint8_t sub_id = rd_u8(p_cur);
        uint16_t volt = rd_u16(p_cur);
        uint16_t curr = rd_u16(p_cur);
        uint16_t total_n = rd_u16(p_cur);
        uint16_t start_idx = rd_u16(p_cur);
        uint8_t frame_n = rd_u8(p_cur);

        (void)wsprintfW(line, L"— 子系统%u (序号%u) —",
                        (unsigned int)(i + 1u), (unsigned int)sub_id);
        out_line(p_ctx, indent, line);
        fmt_word(line, L"可充电储能装置电压", volt, 100, 0, 1, L"V");
        out_line(p_ctx, indent + 1u, line);
        fmt_word(line, L"可充电储能装置电流", curr, 100, 10000, 1, L"A");
        out_line(p_ctx, indent + 1u, line);
        (void)wsprintfW(line, L"单体电池总数: %u", (unsigned int)total_n);
        out_line(p_ctx, indent + 1u, line);
        (void)wsprintfW(line, L"本帧起始电池序号: %u  本帧单体电池总数: %u",
                        (unsigned int)start_idx, (unsigned int)frame_n);
        out_line(p_ctx, indent + 1u, line);
        {
            wchar_t row[GB_LINE_MAX];
            uint32_t col = 0u;

            memset(&row[0], 0, sizeof(row));
            for (j = 0u; (j < frame_n) && (j < (GB_LIST_MAX * 16u)); j++) {
                uint16_t uv = rd_u16(p_cur);
                wchar_t cell[24u];

                if (uv == 0xFFFFu) {
                    (void)wsprintfW(&cell[0], L"[无效] ");
                } else if (uv == 0xFFFEu) {
                    (void)wsprintfW(&cell[0], L"[异常] ");
                } else {
                    (void)wsprintfW(&cell[0], L"%u.%03uV ", (unsigned int)(uv / 1000u),
                                    (unsigned int)(uv % 1000u));
                }
                (void)lstrcatW(&row[0], &cell[0]);
                col++;
                if ((col >= 8u) || ((j + 1u) == frame_n)) {
                    out_line(p_ctx, indent + 2u, &row[0]);
                    memset(&row[0], 0, sizeof(row));
                    col = 0u;
                }
            }
        }
    }
}

/**
 * @brief   解析可充电储能装置温度数据(2016修改单 0x09, 表B.7/B.8)
 *          子系统个数1 + 每子系统: 子系统号1 探针个数2(WORD) 探针温度N×1B
 * @param   p_cur   游标
 * @param   p_ctx   输出
 * @param   indent  缩进
 * @return  无
 */
static void parse_batt_temp16(GB_CUR_T *p_cur, GB_OUT_T *p_ctx, uint32_t indent)
{
    wchar_t line[GB_LINE_MAX];
    uint8_t sub_n = rd_u8(p_cur);
    uint32_t i = 0u;
    uint32_t j = 0u;

    (void)wsprintfW(line, L"可充电储能子系统个数: %u", (unsigned int)sub_n);
    out_line(p_ctx, indent, line);
    for (i = 0u; (i < sub_n) && (i < GB_LIST_MAX); i++) {
        uint8_t sub_id = rd_u8(p_cur);
        uint16_t probe_n = rd_u16(p_cur);

        (void)wsprintfW(line, L"— 子系统%u (序号%u) 温度探针%u个 —",
                        (unsigned int)(i + 1u), (unsigned int)sub_id,
                        (unsigned int)probe_n);
        out_line(p_ctx, indent, line);
        {
            wchar_t row[GB_LINE_MAX];
            uint32_t col = 0u;

            memset(&row[0], 0, sizeof(row));
            for (j = 0u; (j < probe_n) && (j < (GB_LIST_MAX * 16u)); j++) {
                uint8_t t = rd_u8(p_cur);
                wchar_t cell[20u];

                if (t == 0xFFu) {
                    (void)wsprintfW(&cell[0], L"[无效] ");
                } else if (t == 0xFEu) {
                    (void)wsprintfW(&cell[0], L"[异常] ");
                } else {
                    (void)wsprintfW(&cell[0], L"%d℃ ", (int32_t)((int32_t)t - 40));
                }
                (void)lstrcatW(&row[0], &cell[0]);
                col++;
                if ((col >= 10u) || ((j + 1u) == probe_n)) {
                    out_line(p_ctx, indent + 1u, &row[0]);
                    memset(&row[0], 0, sizeof(row));
                    col = 0u;
                }
            }
        }
    }
}

/**
 * @brief   解析动力蓄电池电压数据(0x07)
 * @param   p_cur   游标
 * @param   p_ctx   输出
 * @param   indent  缩进
 * @return  无
 */
static void parse_batt_volt(GB_CUR_T *p_cur, GB_OUT_T *p_ctx, uint32_t indent)
{
    wchar_t line[GB_LINE_MAX];
    uint8_t pack_count = rd_u8(p_cur);
    uint32_t i = 0u;
    uint32_t j = 0u;

    (void)wsprintfW(line, L"电池包总数: %u", (unsigned int)pack_count);
    out_line(p_ctx, indent, line);
    for (i = 0u; (i < pack_count) && (i < GB_LIST_MAX); i++) {
        uint8_t pack_id = rd_u8(p_cur);
        uint16_t pack_v = rd_u16(p_cur);
        uint16_t pack_i = rd_u16(p_cur);
        uint16_t unit_n = rd_u16(p_cur);

        (void)wsprintfW(line, L"— 电池包%u (序号%u) —",
                        (unsigned int)(i + 1u), (unsigned int)pack_id);
        out_line(p_ctx, indent, line);
        fmt_word(line, L"电池包电压", pack_v, 100, 0, 1, L"V");
        out_line(p_ctx, indent + 1u, line);
        fmt_word(line, L"电池包电流", pack_i, 100, 30000, 1, L"A");
        out_line(p_ctx, indent + 1u, line);
        (void)wsprintfW(line, L"最小并联单元总数: %u", (unsigned int)unit_n);
        out_line(p_ctx, indent + 1u, line);
        {
            wchar_t row[GB_LINE_MAX];
            uint32_t col = 0u;

            memset(&row[0], 0, sizeof(row));
            for (j = 0u; (j < unit_n) && (j < (GB_LIST_MAX * 16u)); j++) {
                uint16_t uv = rd_u16(p_cur);
                wchar_t cell[24u];

                if (uv == 0xFFFFu) {
                    (void)wsprintfW(&cell[0], L"[无效] ");
                } else if (uv == 0xFFFEu) {
                    (void)wsprintfW(&cell[0], L"[异常] ");
                } else {
                    (void)wsprintfW(&cell[0], L"%u.%03uV ", (unsigned int)(uv / 1000u),
                                    (unsigned int)(uv % 1000u));
                }
                (void)lstrcatW(&row[0], &cell[0]);
                col++;
                if ((col >= 8u) || ((j + 1u) == unit_n)) {
                    out_line(p_ctx, indent + 2u, &row[0]);
                    memset(&row[0], 0, sizeof(row));
                    col = 0u;
                }
            }
        }
    }
}

/**
 * @brief   解析动力蓄电池温度数据(0x08)
 * @param   p_cur   游标
 * @param   p_ctx   输出
 * @param   indent  缩进
 * @return  无
 */
static void parse_batt_temp(GB_CUR_T *p_cur, GB_OUT_T *p_ctx, uint32_t indent)
{
    wchar_t line[GB_LINE_MAX];
    uint8_t pack_count = rd_u8(p_cur);
    uint32_t i = 0u;
    uint32_t j = 0u;

    (void)wsprintfW(line, L"电池包总数: %u", (unsigned int)pack_count);
    out_line(p_ctx, indent, line);
    for (i = 0u; (i < pack_count) && (i < GB_LIST_MAX); i++) {
        uint8_t pack_id = rd_u8(p_cur);
        uint16_t probe_n = rd_u16(p_cur);
        wchar_t row[GB_LINE_MAX];

        (void)wsprintfW(line, L"— 电池包%u (序号%u) 探针数:%u —",
                        (unsigned int)(i + 1u), (unsigned int)pack_id,
                        (unsigned int)probe_n);
        out_line(p_ctx, indent, line);
        memset(&row[0], 0, sizeof(row));
        for (j = 0u; (j < probe_n) && (j < (GB_LIST_MAX * 8u)); j++) {
            uint8_t t = rd_u8(p_cur);
            wchar_t cell[16u];

            if (t == 0xFFu) {
                (void)wsprintfW(&cell[0], L"[无效] ");
            } else if (t == 0xFEu) {
                (void)wsprintfW(&cell[0], L"[异常] ");
            } else {
                (void)wsprintfW(&cell[0], L"%d℃ ", (int32_t)t - 40);
            }
            (void)lstrcatW(&row[0], &cell[0]);
            if (((j % 12u) == 11u) || ((j + 1u) == probe_n)) {
                out_line(p_ctx, indent + 1u, &row[0]);
                memset(&row[0], 0, sizeof(row));
            }
        }
    }
}

/**
 * @brief   按信息类型分发解析(未知类型展示剩余原始hex)
 * @param   p_cur   游标
 * @param   p_ctx   输出
 * @param   indent  缩进
 * @return  无
 */
/**
 * @brief   信息类型描述(版本感知: 2016的0x06=极值/0x07=报警, 2025相反)
 * @param   v       信息类型编码
 * @param   ver2016 1=2016版
 * @return  描述文本
 */
static const wchar_t *info_desc_v(uint8_t v, uint8_t ver2016)
{
    if (ver2016 != 0u) {
        switch (v)
        {
            case 0x06u: return L"极值数据";
            case 0x07u: return L"报警数据";
            case 0x08u: return L"可充电储能装置电压数据";
            case 0x09u: return L"可充电储能装置温度数据";
            default: break;
        }
    }

    return info_desc(v);
}

static void parse_info_body(GB_CUR_T *p_cur, GB_OUT_T *p_ctx, uint32_t indent)
{
    uint8_t info_type = rd_u8(p_cur);
    wchar_t line[GB_LINE_MAX];

    (void)wsprintfW(line, L"◆ %s (0x%02X)", info_desc_v(info_type, p_cur->ver2016),
                    (unsigned int)info_type);
    out_line(p_ctx, indent, line);

    if (p_cur->ver2016 != 0u) {
        switch (info_type)
        {
            case 0x01u: parse_vehicle(p_cur, p_ctx, indent + 1u); break;
            case 0x02u: parse_motors(p_cur, p_ctx, indent + 1u); break;
            case 0x03u: parse_fuel_cell(p_cur, p_ctx, indent + 1u); break;
            case 0x04u: parse_engine(p_cur, p_ctx, indent + 1u); break;
            case 0x05u: parse_location(p_cur, p_ctx, indent + 1u); break;
            case 0x06u: parse_extreme(p_cur, p_ctx, indent + 1u); break;
            case 0x07u: parse_alarm(p_cur, p_ctx, indent + 1u); break;
            case 0x08u: parse_batt_volt16(p_cur, p_ctx, indent + 1u); break;
            case 0x09u: parse_batt_temp16(p_cur, p_ctx, indent + 1u); break;
            default:
            {
                uint32_t remain = p_cur->len - p_cur->off;
                uint32_t show = (remain > 64u) ? 64u : remain;
                uint32_t i = 0u;

                (void)wsprintfW(line, L"原始数据(前%u/%u字节):", (unsigned int)show,
                                (unsigned int)remain);
                out_line(p_ctx, indent + 1u, line);
                memset(&line[0], 0, sizeof(line));
                for (i = 0u; i < show; i++) {
                    wchar_t hex[4u];

                    (void)wsprintfW(&hex[0], L"%02X", (unsigned int)rd_u8(p_cur));
                    (void)lstrcatW(&line[0], &hex[0]);
                    if (((i % 32u) == 31u) || ((i + 1u) == show)) {
                        out_line(p_ctx, indent + 2u, &line[0]);
                        memset(&line[0], 0, sizeof(line));
                    }
                }
                break;
            }
        }
        return;
    }

    switch (info_type)
    {
        case 0x01u: parse_vehicle(p_cur, p_ctx, indent + 1u); break;
        case 0x02u: parse_motors(p_cur, p_ctx, indent + 1u); break;
        case 0x03u: parse_fuel_cell(p_cur, p_ctx, indent + 1u); break;
        case 0x04u: parse_engine(p_cur, p_ctx, indent + 1u); break;
        case 0x05u: parse_location(p_cur, p_ctx, indent + 1u); break;
        case 0x06u: parse_alarm(p_cur, p_ctx, indent + 1u); break;
        case 0x07u: parse_batt_volt(p_cur, p_ctx, indent + 1u); break;
        case 0x08u: parse_batt_temp(p_cur, p_ctx, indent + 1u); break;
        default:
        {
            uint32_t remain = p_cur->len - p_cur->off;
            uint32_t show = (remain > 64u) ? 64u : remain;
            uint32_t i = 0u;

            (void)wsprintfW(line, L"原始数据(前%u/%u字节):", (unsigned int)show,
                            (unsigned int)remain);
            out_line(p_ctx, indent + 1u, line);
            memset(&line[0], 0, sizeof(line));
            for (i = 0u; i < show; i++) {
                wchar_t hex[4u];

                (void)wsprintfW(&hex[0], L"%02X", (unsigned int)rd_u8(p_cur));
                (void)lstrcatW(&line[0], &hex[0]);
                if (((i % 32u) == 31u) || ((i + 1u) == show)) {
                    out_line(p_ctx, indent + 2u, &line[0]);
                    memset(&line[0], 0, sizeof(line));
                }
            }
            break;
        }
    }
}

/* -------------------------------------------------------------------------- */
/*  内部私有函数: 数据单元解析                                                 */
/* -------------------------------------------------------------------------- */

/**
 * @brief   输出时间字段行
 * @param   p_cur   游标(读6字节时间)
 * @param   p_ctx   输出
 * @param   indent  缩进
 * @return  无
 */
static void out_time(GB_CUR_T *p_cur, GB_OUT_T *p_ctx, uint32_t indent)
{
    wchar_t line[GB_LINE_MAX];
    uint8_t yy = rd_u8(p_cur);
    uint8_t mm = rd_u8(p_cur);
    uint8_t dd = rd_u8(p_cur);
    uint8_t hh = rd_u8(p_cur);
    uint8_t mi = rd_u8(p_cur);
    uint8_t ss = rd_u8(p_cur);

    (void)wsprintfW(line, L"时间: 20%02u-%02u-%02u %02u:%02u:%02u",
                    (unsigned int)yy, (unsigned int)mm, (unsigned int)dd,
                    (unsigned int)hh, (unsigned int)mi, (unsigned int)ss);
    out_line(p_ctx, indent, line);
}

/**
 * @brief   解析数据单元(按命令标识分发)
 * @param   p_cur   游标(位于数据单元首)
 * @param   p_ctx   输出
 * @param   cmd     命令标识
 * @param   resp    应答标志
 * @return  无
 */
static void parse_data_unit(GB_CUR_T *p_cur, GB_OUT_T *p_ctx, uint8_t cmd, uint8_t resp)
{
    uint32_t indent = 1u;
    wchar_t line[GB_LINE_MAX];

    if (resp != 0xFEu) {
        (void)wsprintfW(line, L"应答: 0x%02X (%s)", (unsigned int)resp, resp_desc(resp));
        out_line(p_ctx, indent, line);
        return;
    }

    switch (cmd)
    {
        case 0x01u:   /* 车辆登入 */
        {
            wchar_t txt[64u];

            out_time(p_cur, p_ctx, indent);
            (void)wsprintfW(line, L"登入流水号: %u", (unsigned int)rd_u16(p_cur));
            out_line(p_ctx, indent, line);
            rd_str(p_cur, &txt[0], 64u, 20u);
            (void)wsprintfW(line, L"ICCID: %s", &txt[0]);
            out_line(p_ctx, indent, line);
            if (p_cur->ver2016 != 0u) {
                /* 2016表6: 子系统数n + 编码长度m(全局1个) + n×m编码 */
                uint8_t sub_n = rd_u8(p_cur);
                uint8_t code_m = rd_u8(p_cur);
                uint32_t i = 0u;

                (void)wsprintfW(line, L"可充电储能子系统数: %u", (unsigned int)sub_n);
                out_line(p_ctx, indent, line);
                (void)wsprintfW(line, L"可充电储能系统编码长度: %u", (unsigned int)code_m);
                out_line(p_ctx, indent, line);
                if (code_m == 0u) {
                    out_line(p_ctx, indent + 1u, L"(编码长度0, 不上传编码)");
                }
                for (i = 0u; (i < sub_n) && (i < GB_LIST_MAX) && (code_m != 0u); i++) {
                    rd_str(p_cur, &txt[0], 64u, code_m);
                    (void)wsprintfW(line, L"子系统%u编码: %s",
                                    (unsigned int)(i + 1u), &txt[0]);
                    out_line(p_ctx, indent + 1u, line);
                }
            } else {
                /* 2025表6: BMS数 + 每BMS动力蓄电池包个数 + 包编码(24B) */
                uint8_t bms_n = rd_u8(p_cur);
                uint32_t i = 0u;
                uint32_t total = 0u;

                (void)wsprintfW(line, L"BMS数: %u", (unsigned int)bms_n);
                out_line(p_ctx, indent, line);
                for (i = 0u; (i < bms_n) && (i < GB_LIST_MAX); i++) {
                    uint8_t n = rd_u8(p_cur);

                    total += n;
                    (void)wsprintfW(line, L"BMS%u 电池包数: %u",
                                    (unsigned int)(i + 1u), (unsigned int)n);
                    out_line(p_ctx, indent + 1u, line);
                }
                (void)wsprintfW(line, L"电池包编码(%u个):", (unsigned int)total);
                out_line(p_ctx, indent, line);
                for (i = 0u; (i < total) && (i < (GB_LIST_MAX * 4u)); i++) {
                    rd_str(p_cur, &txt[0], 64u, 24u);
                    (void)wsprintfW(line, L"包%u: %s", (unsigned int)(i + 1u), &txt[0]);
                    out_line(p_ctx, indent + 1u, line);
                }
            }
            break;
        }
        case 0x04u:   /* 车辆登出 */
        {
            out_time(p_cur, p_ctx, indent);
            (void)wsprintfW(line, L"登出流水号: %u", (unsigned int)rd_u16(p_cur));
            out_line(p_ctx, indent, line);
            break;
        }
        case 0x05u:   /* 平台登入 */
        {
            wchar_t txt[64u];

            out_time(p_cur, p_ctx, indent);
            (void)wsprintfW(line, L"登入流水号: %u", (unsigned int)rd_u16(p_cur));
            out_line(p_ctx, indent, line);
            rd_str(p_cur, &txt[0], 64u, 12u);
            (void)wsprintfW(line, L"平台用户名: %s", &txt[0]);
            out_line(p_ctx, indent, line);
            rd_str(p_cur, &txt[0], 64u, 20u);
            (void)wsprintfW(line, L"平台密码: %s", &txt[0]);
            out_line(p_ctx, indent, line);
            (void)wsprintfW(line, L"加密规则: 0x%02X", (unsigned int)rd_u8(p_cur));
            out_line(p_ctx, indent, line);
            break;
        }
        case 0x06u:   /* 平台登出 */
        {
            out_time(p_cur, p_ctx, indent);
            (void)wsprintfW(line, L"登出流水号: %u", (unsigned int)rd_u16(p_cur));
            out_line(p_ctx, indent, line);
            break;
        }
        case 0x02u:
        case 0x03u:   /* 实时/补发上报 */
        {
            out_time(p_cur, p_ctx, indent);
            while ((p_cur->off < p_cur->len) && (p_cur->truncated == 0u)) {
                parse_info_body(p_cur, p_ctx, indent);
            }
            break;
        }
        case 0x07u:   /* 心跳: 数据单元为空 */
        {
            out_line(p_ctx, indent, L"(心跳, 数据单元为空)");
            break;
        }
        case 0x08u:   /* 终端校时: 数据单元为6字节时间 */
        {
            out_time(p_cur, p_ctx, indent);
            break;
        }
        default:
        {
            uint32_t remain = p_cur->len - p_cur->off;
            uint32_t i = 0u;

            (void)wsprintfW(line, L"原始数据(%u字节):", (unsigned int)remain);
            out_line(p_ctx, indent, line);
            memset(&line[0], 0, sizeof(line));
            for (i = 0u; i < remain; i++) {
                wchar_t hex[4u];

                (void)wsprintfW(&hex[0], L"%02X", (unsigned int)rd_u8(p_cur));
                (void)lstrcatW(&line[0], &hex[0]);
                if (((i % 32u) == 31u) || ((i + 1u) == remain)) {
                    out_line(p_ctx, indent + 1u, &line[0]);
                    memset(&line[0], 0, sizeof(line));
                }
            }
            break;
        }
    }
}

/* -------------------------------------------------------------------------- */
/*  内部私有函数: 单帧解析                                                     */
/* -------------------------------------------------------------------------- */

/**
 * @brief   解析单帧并输出报告
 * @param   p_frame   [in] 帧数据(含帧头与校验)
 * @param   frame_len 帧长度
 * @param   frame_idx 帧序号(1起)
 * @param   p_ctx     输出
 * @return  1: 成功; 0: 失败(报告已含原因)
 */
static uint8_t parse_frame(const uint8_t *p_frame, uint32_t frame_len,
                           uint32_t frame_idx, GB_OUT_T *p_ctx)
{
    wchar_t line[GB_LINE_MAX];
    wchar_t vin[GB_VIN_LEN + 2u];
    uint8_t cmd = 0u;
    uint8_t resp = 0u;
    uint8_t enc = 0u;
    uint16_t data_len = 0u;
    uint32_t bcc_calc = 0u;
    uint32_t i = 0u;

    (void)wsprintfW(line, L"══ 第 %u 帧 (%u字节) ══", (unsigned int)frame_idx,
                    (unsigned int)frame_len);
    out_line(p_ctx, 0u, line);
    out_mark_frame(p_ctx);

    if ((p_frame[0] == 0x23u) && (p_frame[1] == 0x23u)) {
        out_line(p_ctx, 1u, L"起始符: 0x2323 (## / 2016版)");
    } else if ((p_frame[0] == 0x24u) && (p_frame[1] == 0x24u)) {
        out_line(p_ctx, 1u, L"起始符: 0x2424 ($$ / 2025版)");
    } else {
        (void)wsprintfW(line, L"✗ 起始符: 0x%02X%02X (无效, 期望 2323/2424)",
                        (unsigned int)p_frame[0], (unsigned int)p_frame[1]);
        out_line(p_ctx, 1u, line);
        return 0u;
    }

    cmd = p_frame[2];
    resp = p_frame[3];
    memset(&vin[0], 0, sizeof(vin));
    for (i = 0u; i < GB_VIN_LEN; i++) {
        uint8_t ch = p_frame[4u + i];

        vin[i] = ((ch >= 0x20u) && (ch < 0x7Fu)) ? (wchar_t)ch : L'.';
    }
    enc = p_frame[21u];
    data_len = (uint16_t)(((uint32_t)p_frame[22u] << 8) | (uint32_t)p_frame[23u]);

    (void)wsprintfW(line, L"命令标识: 0x%02X (%s)", (unsigned int)cmd, cmd_desc(cmd));
    out_line(p_ctx, 1u, line);
    (void)wsprintfW(line, L"应答标志: 0x%02X (%s)", (unsigned int)resp, resp_desc(resp));
    out_line(p_ctx, 1u, line);
    (void)wsprintfW(line, L"VIN: %s", &vin[0]);
    out_line(p_ctx, 1u, line);
    (void)wsprintfW(line, L"加密方式: 0x%02X (%s)", (unsigned int)enc, enc_desc(enc));
    out_line(p_ctx, 1u, line);
    (void)wsprintfW(line, L"数据单元长度: %u 字节", (unsigned int)data_len);
    out_line(p_ctx, 1u, line);

    if (frame_len < (GB_HDR_LEN + (uint32_t)data_len + 1u)) {
        (void)wsprintfW(line, L"✗ 数据不足: 需 %u 字节, 实际 %u 字节(可能被截断)",
                        (unsigned int)(GB_HDR_LEN + (uint32_t)data_len + 1u),
                        (unsigned int)frame_len);
        out_line(p_ctx, 1u, line);
        return 0u;
    }

    for (i = 2u; i < (GB_HDR_LEN + (uint32_t)data_len); i++) {
        bcc_calc ^= (uint32_t)p_frame[i];
    }
    if ((uint8_t)bcc_calc != p_frame[GB_HDR_LEN + (uint32_t)data_len]) {
        (void)wsprintfW(line, L"✗ 校验码错误: 计算值 0x%02X, 接收值 0x%02X",
                        (unsigned int)bcc_calc,
                        (unsigned int)p_frame[GB_HDR_LEN + (uint32_t)data_len]);
        out_line(p_ctx, 1u, line);
        return 0u;
    }
    (void)wsprintfW(line, L"校验码: 0x%02X ✓ 通过",
                    (unsigned int)p_frame[GB_HDR_LEN + (uint32_t)data_len]);
    out_line(p_ctx, 1u, line);

    {
        GB_CUR_T cur;

        cur.p_data = &p_frame[GB_HDR_LEN];
        cur.len = (uint32_t)data_len;
        cur.off = 0u;
        cur.truncated = 0u;
        cur.ver2016 = ((p_frame[0] == 0x23u) && (p_frame[1] == 0x23u)) ? 1u : 0u;
        parse_data_unit(&cur, p_ctx, cmd, resp);
        if (cur.truncated != 0u) {
            out_line(p_ctx, 1u, L"⚠ 数据单元不完整(部分字段缺失)");
        }
    }

    return 1u;
}

/* -------------------------------------------------------------------------- */
/*  外部函数                                                                   */
/* -------------------------------------------------------------------------- */


const wchar_t *gb32960_cmd_desc(uint8_t cmd)
{
    return cmd_desc(cmd);
}

uint32_t gb32960_decode_split(const wchar_t *p_hex_text, uint8_t *p_bytes, uint32_t bytes_cap,
                              uint32_t *p_offs, uint32_t *p_lens, uint32_t frame_cap,
                              wchar_t *p_err, uint32_t err_cap)
{
    uint32_t byte_cnt = 0u;
    uint32_t text_len = 0u;
    uint32_t hex_pos = 0u;
    uint32_t frame_start = 0u;
    uint32_t frame_cnt = 0u;
    uint32_t i = 0u;
    uint8_t hi = 0u;
    uint8_t have_hi = 0u;

    if ((p_hex_text == NULL) || (p_bytes == NULL) || (p_offs == NULL) || (p_lens == NULL)) {
        return 0u;
    }
    if (p_err != NULL) {
        p_err[0] = L'\0';
    }
    text_len = (uint32_t)lstrlenW(p_hex_text);

    /* hex文本 -> 字节流(容错: 忽略空白/逗号/冒号/分号, 0x前缀) */
    for (hex_pos = 0u; hex_pos < text_len; hex_pos++) {
        wchar_t ch = p_hex_text[hex_pos];
        uint8_t val = 0u;
        uint8_t is_hex = 1u;

        if ((ch >= L'0') && (ch <= L'9')) {
            val = (uint8_t)(ch - L'0');
        } else if ((ch >= L'A') && (ch <= L'F')) {
            val = (uint8_t)(ch - L'A' + 10u);
        } else if ((ch >= L'a') && (ch <= L'f')) {
            val = (uint8_t)(ch - L'a' + 10u);
        } else if ((ch == L'x') || (ch == L'X')) {
            is_hex = 0u;   /* 0x前缀的x忽略(前导0已成半字节, 丢弃) */
            if (have_hi != 0u) {
                have_hi = 0u;
            }
        } else {
            is_hex = 0u;   /* 分隔符等忽略 */
        }

        if (is_hex != 0u) {
            if (have_hi == 0u) {
                hi = val;
                have_hi = 1u;
            } else {
                if (byte_cnt < bytes_cap) {
                    p_bytes[byte_cnt] = (uint8_t)((hi << 4) | val);
                }
                byte_cnt++;
                have_hi = 0u;
            }
        }
    }
    if (have_hi != 0u) {
        if (byte_cnt < bytes_cap) {
            p_bytes[byte_cnt] = (uint8_t)(hi << 4);
        }
        byte_cnt++;
    }
    if (byte_cnt > bytes_cap) {
        if (p_err != NULL) {
            (void)wsprintfW(p_err, L"✗ 输入过长: %u 字节 (上限 %u 字节)",
                            (unsigned int)byte_cnt, (unsigned int)bytes_cap);
        }
        return 0u;
    }
    if (byte_cnt < 26u) {
        if (p_err != NULL) {
            (void)wsprintfW(p_err, L"✗ 数据过短: %u 字节 (最小26字节)",
                            (unsigned int)byte_cnt);
        }
        return 0u;
    }

    /* 自动定位首个起始符(跳过前置噪声) */
    frame_start = 0u;
    while (((frame_start + 1u) < byte_cnt) &&
           !(((p_bytes[frame_start] == 0x23u) && (p_bytes[frame_start + 1] == 0x23u)) ||
             ((p_bytes[frame_start] == 0x24u) && (p_bytes[frame_start + 1] == 0x24u)))) {
        frame_start++;
    }
    if ((frame_start + 26u) > byte_cnt) {
        if (p_err != NULL) {
            (void)lstrcpynW(p_err, L"✗ 未找到有效起始符(2323/2424)", (int)err_cap);
        }
        return 0u;
    }

    /* 多帧连报: 按帧头+长度切分(不校验BCC, 解析时校验) */
    i = frame_start;
    while ((i + 26u) <= byte_cnt) {
        uint16_t dlen = (uint16_t)(((uint32_t)p_bytes[i + 22u] << 8) |
                                   (uint32_t)p_bytes[i + 23u]);
        uint32_t flen = GB_HDR_LEN + (uint32_t)dlen + 1u;

        if ((i + flen) > byte_cnt) {
            break;   /* 尾部不完整帧: 忽略(解析报告由单帧接口生成) */
        }
        if (frame_cnt >= frame_cap) {
            break;   /* 帧数达数组容量 */
        }
        p_offs[frame_cnt] = i;
        p_lens[frame_cnt] = flen;
        frame_cnt++;
        i += flen;
    }
    if (frame_cnt == 0u) {
        if (p_err != NULL) {
            (void)lstrcpynW(p_err, L"✗ 无可解析的完整帧", (int)err_cap);
        }
        return 0u;
    }

    return frame_cnt;
}

uint32_t gb32960_parse_frame_nodes(const uint8_t *p_frame, uint32_t frame_len,
                                   uint32_t frame_idx, GB32960_NODE_T *p_nodes,
                                   uint32_t *p_count, uint32_t node_cap)
{
    GB_OUT_T ctx;
    uint8_t ret = 0u;

    if ((p_frame == NULL) || (p_nodes == NULL) || (p_count == NULL) ||
        (frame_len < 26u) || (*p_count >= node_cap)) {
        return 0u;
    }
    memset(&ctx, 0, sizeof(ctx));
    ctx.p_nodes = p_nodes;
    ctx.cap = node_cap;
    ctx.count = *p_count;
    ret = parse_frame(p_frame, frame_len, frame_idx, &ctx);
    *p_count = ctx.count;

    return (uint32_t)ret;
}

void gb32960_nodes_to_text(const GB32960_NODE_T *p_nodes, uint32_t count,
                           wchar_t *p_out, uint32_t out_cap)
{
    uint32_t i = 0u;
    uint32_t pos = 0u;

    if ((p_nodes == NULL) || (p_out == NULL) || (out_cap < 2u)) {
        return;
    }
    p_out[0] = L'\0';

    for (i = 0u; i < count; i++) {
        const GB32960_NODE_T *p_node = &p_nodes[i];
        uint32_t k = 0u;
        uint32_t text_len = (uint32_t)lstrlenW(&p_node->text[0]);
        uint32_t need = ((uint32_t)p_node->depth * 2u) + text_len + 2u;
        uint8_t frame_head = (((p_node->flags & GB32960_NODE_FLAG_FRAME) != 0u) &&
                              (i > 0u)) ? 1u : 0u;

        if (frame_head != 0u) {
            need += 2u;   /* 帧间空行 */
        }
        if ((pos + need + 1u) >= out_cap) {
            break;   /* 输出容量不足: 截断 */
        }
        if (frame_head != 0u) {
            p_out[pos] = L'\r';
            p_out[pos + 1u] = L'\n';
            pos += 2u;
        }
        for (k = 0u; k < (uint32_t)p_node->depth; k++) {
            p_out[pos] = L' ';
            p_out[pos + 1u] = L' ';
            pos += 2u;
        }
        memcpy(&p_out[pos], &p_node->text[0], text_len * sizeof(wchar_t));
        pos += text_len;
        p_out[pos] = L'\r';
        p_out[pos + 1u] = L'\n';
        pos += 2u;
        p_out[pos] = L'\0';
    }
}

uint32_t gb32960_parse_text(const wchar_t *p_hex_text, wchar_t *p_out, uint32_t out_cap)
{
    uint32_t offs[GB32960_FRAME_LIST_MAX];
    uint32_t lens[GB32960_FRAME_LIST_MAX];
    uint32_t frames = 0u;
    uint32_t count = 0u;
    uint32_t ok_frames = 0u;
    uint32_t i = 0u;
    wchar_t err[160];

    if ((p_hex_text == NULL) || (p_out == NULL) || (out_cap < 64u)) {
        return 0u;
    }
    memset(&offs[0], 0, sizeof(offs));
    memset(&lens[0], 0, sizeof(lens));
    memset(&err[0], 0, sizeof(err));

    frames = gb32960_decode_split(p_hex_text, &g_gb_bytes[0], GB32960_FRAME_MAX,
                                  &offs[0], &lens[0], GB32960_FRAME_LIST_MAX,
                                  &err[0], (uint32_t)(sizeof(err) / sizeof(err[0])));
    if (frames == 0u) {
        (void)lstrcpynW(p_out, (err[0] != L'\0') ? &err[0] : L"✗ 解析失败", (int)out_cap);
        return 0u;
    }

    for (i = 0u; i < frames; i++) {
        ok_frames += gb32960_parse_frame_nodes(&g_gb_bytes[offs[i]], lens[i], (i + 1u),
                                               &g_gb_nodes[0], &count, GB32960_NODE_MAX);
    }
    gb32960_nodes_to_text(&g_gb_nodes[0], count, p_out, out_cap);
    if (count == 0u) {
        (void)lstrcpynW(p_out, L"✗ 解析失败", (int)out_cap);
        return 0u;
    }

    return ok_frames;
}
