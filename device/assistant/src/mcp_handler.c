/**
 * @file mcp_handler.c
 * @brief MCP（Model Context Protocol）处理器实现
 *
 * 实现MCP协议的设备端处理，包括：
 * - 动态加载设备控制库（libmsg_server_api.so）
 * - MCP工具调用处理（获取设备状态、设置音量/亮度、重启/关机等）
 * - IoT指令处理
 * - JSON-RPC协议响应
 * - 系统信息读取（/proc文件系统）
 *
 * 注意：MCP协议中的 "xiaozhi-assistant" 是服务名标识，保留不改
 */

#include "mcp_handler.h"
#include "plog.h"
#include "xiaozhi_config.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <dlfcn.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>
#include <linux/input.h>
#include "platform_power.h"
#include "use_limit.h"
#include "display_ctrl.h"
#include "reverse/applib_api.h"   /* get_config/set_config/sync_config (libapconfig) */

/* 动态加载符号的宏，加载失败时输出警告日志 */
#define LOAD_SYM(h, name, type)                     \
    do                                              \
    {                                               \
        mcp->name = (type)dlsym(h, #name);          \
        if (!mcp->name)                             \
            PLOG_W("MCP", "符号未找到: %s", #name); \
    } while (0)

/**
 * @brief 初始化MCP处理器
 * @param mcp MCP处理器实例指针
 * @return 0成功，-1失败
 *
 * 动态加载libmsg_server_api.so库并解析所需的函数符号
 */
int mcp_handler_init(mcp_handler_t *mcp)
{
    if (!mcp)
        return -1;
    memset(mcp, 0, sizeof(*mcp));

    /* 动态加载设备控制库 */
    mcp->lib_handle = dlopen("libmsg_server_api.so", RTLD_NOW);
    if (!mcp->lib_handle)
    {
        PLOG_E("MCP", "加载 libmsg_server_api.so 失败: %s", dlerror());
        return -1;
    }

    /* 加载音频控制函数 */
    LOAD_SYM(mcp->lib_handle, sound_set_sys_volume, int (*)(int));
    LOAD_SYM(mcp->lib_handle, sound_get_sys_volume, int (*)(void));
    LOAD_SYM(mcp->lib_handle, sound_set_sys_mute, int (*)(int));
    LOAD_SYM(mcp->lib_handle, sound_is_sys_mute, int (*)(void));

    LOAD_SYM(mcp->lib_handle, power_get_charge_status, int (*)(int *));
    LOAD_SYM(mcp->lib_handle, power_get_battery_cap, int (*)(void));
    LOAD_SYM(mcp->lib_handle, power_get_battery_voltage, int (*)(void));

    /* 加载TTS播放函数 */
    LOAD_SYM(mcp->lib_handle, sound_tts_play, void (*)(int));

    PLOG_I("MCP", "初始化完成，已加载 libmsg_server_api.so");
    return 0;
}

/**
 * @brief 销毁MCP处理器，释放资源
 * @param mcp MCP处理器实例指针
 */
void mcp_handler_destroy(mcp_handler_t *mcp)
{
    if (!mcp)
        return;
    if (mcp->lib_handle)
    {
        dlclose(mcp->lib_handle);
        mcp->lib_handle = NULL;
    }
    PLOG_I("MCP", "已销毁");
}

/**
 * @brief 设置JSON消息发送回调
 * @param mcp MCP处理器实例指针
 * @param send_cb 发送回调函数
 * @param user_data 传递给回调的用户数据
 */
void mcp_handler_set_send_cb(mcp_handler_t *mcp, mcp_send_json_cb_t send_cb, void *user_data)
{
    if (!mcp)
        return;
    mcp->send_json = send_cb;
    mcp->user_data = user_data;
}

/**
 * @brief 从JSON数据中查找指定键的字符串值
 * @param json JSON数据指针
 * @param len JSON数据长度
 * @param key 要查找的键名
 * @param out 输出缓冲区
 * @param out_size 输出缓冲区大小
 * @return 找到返回输出缓冲区指针，未找到返回NULL
 */
static const char *find_string(const char *json, size_t len, const char *key, char *out, int out_size)
{
    char search_key[128];
    snprintf(search_key, sizeof(search_key), "\"%s\"", key);

    const char *p = (const char *)memmem(json, len, search_key, strlen(search_key));
    if (!p)
        return NULL;

    p += strlen(search_key);
    while (p < json + len && (*p == ' ' || *p == ':' || *p == '\t'))
        p++;
    if (p >= json + len || *p != '"')
        return NULL;
    p++;

    /* 提取字符串值，处理转义字符 */
    int i = 0;
    while (p < json + len && *p != '"' && i < out_size - 1)
    {
        if (*p == '\\' && p + 1 < json + len)
        {
            p++;
            switch (*p)
            {
            case 'n':
                out[i++] = '\n';
                break;
            case 'r':
                out[i++] = '\r';
                break;
            case 't':
                out[i++] = '\t';
                break;
            case '"':
                out[i++] = '"';
                break;
            case '\\':
                out[i++] = '\\';
                break;
            default:
                out[i++] = *p;
                break;
            }
        }
        else
        {
            out[i++] = *p;
        }
        p++;
    }
    out[i] = '\0';
    return out;
}

/**
 * @brief 从JSON数据中查找指定键的整数值
 * @param json JSON数据指针
 * @param len JSON数据长度
 * @param key 要查找的键名
 * @param default_val 默认值
 * @return 找到的整数值，未找到返回默认值
 */
static int find_int(const char *json, size_t len, const char *key, int default_val)
{
    char search_key[128];
    snprintf(search_key, sizeof(search_key), "\"%s\"", key);
    const char *p = (const char *)memmem(json, len, search_key, strlen(search_key));
    if (!p)
        return default_val;
    p += strlen(search_key);
    while (p < json + len && (*p == ' ' || *p == ':' || *p == '\t'))
        p++;
    return atoi(p);
}

/**
 * @brief 把文本转义成可安全嵌入 JSON 字符串的形式
 *
 * 工具回复里会出现歌名、文件路径等外部字符串, 理论上可能带引号或反斜杠;
 * 一旦原样塞进 JSON, 云端解析失败会直接断连(同 2026-08-30 截断事故形态),
 * 所以统一在这里转义, 各工具不必逐处操心。
 *
 * @return out 中的字节数
 */
static int json_escape_into(const char *in, char *out, size_t out_sz)
{
    size_t k = 0;
    if (out_sz == 0)
        return 0;
    for (const char *p = in; *p; p++)
    {
        unsigned char c = (unsigned char)*p;
        const char *rep = NULL;
        switch (c)
        {
        case '"':
            rep = "\\\"";
            break;
        case '\\':
            rep = "\\\\";
            break;
        case '\n':
            rep = "\\n";
            break;
        case '\r':
            rep = "\\r";
            break;
        case '\t':
            rep = "\\t";
            break;
        default:
            break;
        }
        if (rep)
        {
            if (k + 2 >= out_sz)
                break;
            out[k++] = rep[0];
            out[k++] = rep[1];
        }
        else if (c < 0x20)
        {
            continue; /* 其余控制字符直接丢弃 */
        }
        else
        {
            if (k + 1 >= out_sz)
                break;
            out[k++] = (char)c;
        }
    }
    out[k] = '\0';
    return (int)k;
}

/**
 * @brief 发送MCP成功响应
 * @param mcp MCP处理器实例指针
 * @param id 请求ID
 * @param text 响应文本内容
 */
static void send_mcp_response(mcp_handler_t *mcp, int64_t id, const char *text)
{
    if (!mcp->send_json)
        return;

    char esc[1200];
    json_escape_into(text, esc, sizeof(esc));

    char json[2048];
    int n = snprintf(json, sizeof(json),
                     "{\"type\":\"mcp\",\"payload\":{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"content\":[{\"type\":\"text\",\"text\":\"%s\"}]}}}",
                     (long long)id, esc);
    if (n >= (int)sizeof(json) - 1)
        PLOG_E("MCP", "响应被截断(%d), JSON 非法!", n);

    mcp->send_json(json, n, mcp->user_data);
}

/**
 * @brief 发送MCP错误响应
 * @param mcp MCP处理器实例指针
 * @param id 请求ID
 * @param code 错误码
 * @param message 错误消息
 */
static void send_mcp_error(mcp_handler_t *mcp, int64_t id, int code, const char *message)
{
    if (!mcp->send_json)
        return;

    char esc[1200];
    json_escape_into(message, esc, sizeof(esc));

    char json[2048];
    int n = snprintf(json, sizeof(json),
                     "{\"type\":\"mcp\",\"payload\":{\"jsonrpc\":\"2.0\",\"id\":%lld,\"error\":{\"code\":%d,\"message\":\"%s\"}}}",
                     (long long)id, code, esc);
    if (n >= (int)sizeof(json) - 1)
        PLOG_E("MCP", "错误响应被截断(%d), JSON 非法!", n);

    mcp->send_json(json, n, mcp->user_data);
}

/**
 * @brief 从/proc文件中读取指定键的整数值
 * @param path /proc文件路径
 * @param key 要查找的键名
 * @return 找到的整数值，未找到返回-1
 */
static int read_proc_int(const char *path, const char *key)
{
    FILE *f = fopen(path, "r");
    if (!f)
        return -1;
    char line[256];
    int val = -1;
    while (fgets(line, sizeof(line), f))
    {
        if (strstr(line, key) == line)
        {
            char *p = line + strlen(key);
            while (*p == ' ' || *p == ':')
                p++;
            val = atoi(p);
            break;
        }
    }
    fclose(f);
    return val;
}

static int inject_key_event(int key_code)
{
    int fd = open("/dev/input/event2", O_WRONLY | O_NONBLOCK);
    if (fd < 0)
    {
        PLOG_W("MCP", "inject_key: 打开/dev/input/event2失败: %m");
        return -1;
    }
    struct input_event ev;
    memset(&ev, 0, sizeof(ev));
    gettimeofday(&ev.time, NULL);
    ev.type = EV_KEY;
    ev.code = key_code;
    ev.value = 1;
    write(fd, &ev, sizeof(ev));
    memset(&ev, 0, sizeof(ev));
    gettimeofday(&ev.time, NULL);
    ev.type = EV_SYN;
    ev.code = SYN_REPORT;
    ev.value = 0;
    write(fd, &ev, sizeof(ev));
    memset(&ev, 0, sizeof(ev));
    gettimeofday(&ev.time, NULL);
    ev.type = EV_KEY;
    ev.code = key_code;
    ev.value = 0;
    write(fd, &ev, sizeof(ev));
    memset(&ev, 0, sizeof(ev));
    gettimeofday(&ev.time, NULL);
    ev.type = EV_SYN;
    ev.code = SYN_REPORT;
    ev.value = 0;
    write(fd, &ev, sizeof(ev));
    close(fd);
    return 0;
}

static int inject_key_repeat(int key_code, int count)
{
    for (int i = 0; i < count; i++)
    {
        if (inject_key_event(key_code) < 0)
            return -1;
        if (i < count - 1)
            usleep(80000);
    }
    PLOG_I("MCP", "inject_key_repeat: code=%d count=%d", key_code, count);
    return 0;
}

/* ---- SD 卡本地曲库检索 ----
 * 卡里的文件是"歌手 - 歌名.flac"这种自由命名, 云端模型给的查询却是
 * "挪威的森林"这类短串, 所以用"原串子串 + 去分隔符小写子串"两路匹配:
 *   中文查询(斑马)      -> 原串子串命中 "宋冬野 - 斑马，斑马.flac"
 *   英文查询(take me)   -> 归一化后命中 "Michael... - Take Me To Your Heart.flac"
 * 扫描深度与条目数都封顶: MCP 线程同时还要处理音量/关机指令, 不能被一个
 * 塞了几千首歌的卡拖住。 */

#define MUSIC_ROOT "/mnt/card"
#define MUSIC_SCAN_MAX 4000
#define MUSIC_LIST_MAX 10

typedef struct
{
    char query_raw[256];
    char query_norm[256];
    char best_path[512];
    char best_name[160];
    int best_score;
    int matches;
} music_search_t;

static int audio_ext_ok(const char *name)
{
    static const char *const exts[] = {".flac", ".mp3", ".wav", ".m4a",
                                       ".aac", ".ogg", ".ape", ".wma", NULL};
    size_t n = strlen(name);
    for (int i = 0; exts[i]; i++)
    {
        size_t e = strlen(exts[i]);
        if (n <= e)
            continue;
        const char *tail = name + n - e;
        int same = 1;
        for (size_t k = 0; k < e; k++)
        {
            char a = tail[k], b = exts[i][k];
            if (a >= 'A' && a <= 'Z')
                a = (char)(a - 'A' + 'a');
            if (a != b)
            {
                same = 0;
                break;
            }
        }
        if (same)
            return 1;
    }
    return 0;
}

/* 归一化: 丢掉空白与常见分隔符, ASCII 转小写, 截断到 out_sz-1 */
/**
 * @brief 取 UTF-8 首字符的字节长度(用于按字符而不是按字节做比较)
 */
static size_t music_utf8_len(unsigned char c)
{
    if (c < 0x80)
        return 1;
    if ((c & 0xE0) == 0xC0)
        return 2;
    if ((c & 0xF0) == 0xE0)
        return 3;
    if ((c & 0xF8) == 0xF0)
        return 4;
    return 1;
}

/**
 * @brief 归一化歌名: 去空白/标点、英文转小写, 用于宽松比对
 *
 * 全角标点必须一起剔除: 卡里 "宋冬野 - 斑马，斑马.flac" 的那个逗号是
 * U+FF0C(EF BC 8C), 只滤半角 "," 的话归一化结果是 "宋冬野斑马，斑马",
 * 用户说"斑马斑马"永远命中不了(2026-12-13 实机)。
 */
static void music_norm(const char *in, char *out, size_t out_sz)
{
    size_t j = 0;
    const unsigned char *p = (const unsigned char *)in;

    while (*p && j + 4 < out_sz)
    {
        unsigned int cp;
        size_t len;

        if (*p < 0x80)
        {
            cp = *p;
            len = 1;
        }
        else if ((*p & 0xE0) == 0xC0 && p[1])
        {
            cp = ((unsigned int)(*p & 0x1F) << 6) | (p[1] & 0x3F);
            len = 2;
        }
        else if ((*p & 0xF0) == 0xE0 && p[1] && p[2])
        {
            cp = ((unsigned int)(*p & 0x0F) << 12) | ((unsigned int)(p[1] & 0x3F) << 6) | (p[2] & 0x3F);
            len = 3;
        }
        else
        {
            p += 1;
            continue;
        }

        int drop = 0;
        if (cp <= 0x20)
            drop = 1;
        else if (cp < 0x80 && strchr("-_.',()[]", (int)cp))
            drop = 1;
        else if (cp == 0x3000)                     /* 全角空格 */
            drop = 1;
        else if (cp >= 0x3001 && cp <= 0x3003)     /* 、。〈〉 */
            drop = 1;
        else if (cp == 0x300A || cp == 0x300B)     /* 《》 */
            drop = 1;
        else if (cp == 0x3010 || cp == 0x3011)     /* 【】 */
            drop = 1;
        else if (cp == 0x00B7)                     /* · */
            drop = 1;
        else if (cp >= 0x2010 && cp <= 0x2027)     /* — – … “ ” ‘ ’ */
            drop = 1;
        else if (cp >= 0xFF01 && cp <= 0xFF20)     /* ！＂＃…～ 全角 ASCII 区 */
            drop = 1;
        else if (cp >= 0xFF3B && cp <= 0xFF40)
            drop = 1;
        else if (cp >= 0xFF5B && cp <= 0xFF65)     /* －～ 全角收尾 */
            drop = 1;

        if (!drop)
        {
            if (cp >= 'A' && cp <= 'Z')
                cp = cp - 'A' + 'a';
            if (len == 1)
            {
                out[j++] = (char)cp;
            }
            else
            {
                memcpy(out + j, p, len);
                j += len;
            }
        }
        p += len;
    }
    out[j] = '\0';
}

/**
 * @brief 近似包含: hay 中是否存在一段与 needle 逐字比较至多差 max_diff 个字符
 *
 * 用于同音/近音误听说: 卡里是 "安和桥", 用户说 "安河桥", 直接子串匹配永远
 * 落空。按字符(不是字节)对齐滑动, 避免 UTF-8 多字节被切碎后误判。
 */
static int music_near_match(const char *hay, const char *needle, int max_diff)
{
    if (!hay || !needle || needle[0] == '\0')
        return 0;

    for (const char *p = hay; *p; p += music_utf8_len((unsigned char)*p))
    {
        const char *h = p;
        const char *n = needle;
        int diff = 0;

        while (*n)
        {
            if (*h == '\0')
            {
                diff = max_diff + 1;
                break;
            }
            size_t hl = music_utf8_len((unsigned char)*h);
            size_t nl = music_utf8_len((unsigned char)*n);
            if (hl != nl || memcmp(h, n, hl) != 0)
            {
                if (++diff > max_diff)
                    break;
            }
            h += hl;
            n += nl;
        }

        if (diff <= max_diff && *n == '\0')
            return 1;
    }
    return 0;
}

static void music_scan_dir(const char *dir, int depth, music_search_t *ms)
{
    if (depth > 3 || ms->matches >= MUSIC_SCAN_MAX)
        return;

    DIR *d = opendir(dir);
    if (!d)
        return;

    struct dirent *ent;
    while ((ent = readdir(d)) != NULL)
    {
        if (ent->d_name[0] == '.')
            continue;
        /* 卷信息目录是系统生成的, 里面没有歌, 且递归进去可能被权限拖慢 */
        if (strncmp(ent->d_name, "System Volume", 13) == 0)
            continue;

        char path[640];
        snprintf(path, sizeof(path), "%s/%s", dir, ent->d_name);
        struct stat st;
        if (stat(path, &st) != 0)
            continue;
        if (S_ISDIR(st.st_mode))
        {
            music_scan_dir(path, depth + 1, ms);
            continue;
        }
        if (!audio_ext_ok(ent->d_name))
            continue;
        if (ms->matches >= MUSIC_SCAN_MAX)
            break;

        char fn_norm[256];
        music_norm(ent->d_name, fn_norm, sizeof(fn_norm));

        int exact = 0;
        if (ms->query_raw[0] && strstr(ent->d_name, ms->query_raw))
            exact = 1;
        else if (ms->query_norm[0] && strstr(fn_norm, ms->query_norm))
            exact = 1;

        /* 近似一路兜底: 同音字 / 近音误听(卡里"安和桥", 用户说"安河桥")。
         * 门槛 9 字节 = 3 个汉字, 两字词容错相似度只 50%, 会大面积误命中。 */
        int near = 0;
        if (!exact && strlen(ms->query_norm) >= 9)
            near = music_near_match(fn_norm, ms->query_norm, 1);

        if (!exact && !near)
            continue;

        ms->matches++;

        /* 排序偏好: 名字越短越可能是正主("挪威的森林.flac" 胜过
         * "...挪威的森林 现场版 2019.flac"); 以查询打头的再加一档。
         * 近似命中整体降一档, 保证精确命中永远优先。 */
        int score = 1000 - (int)strlen(ent->d_name);
        size_t qn = strlen(ms->query_norm);
        if (exact && qn > 0 && strncmp(fn_norm, ms->query_norm, qn) == 0 &&
            strlen(fn_norm) - qn <= 8)
            score += 500;
        if (near)
            score -= 600;

        if (score > ms->best_score)
        {
            ms->best_score = score;
            strncpy(ms->best_path, path, sizeof(ms->best_path) - 1);
            strncpy(ms->best_name, ent->d_name, sizeof(ms->best_name) - 1);
        }
    }
    closedir(d);
}

/**
 * @brief 在卡里按名字找一首歌
 * @return 0=找到(out_path/out_name 有效), -1=没找到
 */
static int card_find_track(const char *query, char *out_path, size_t path_sz,
                           char *out_name, size_t name_sz, int *out_matches)
{
    static music_search_t ms; /* MCP 线程单线程调用, 静态化省 1KB 栈 */

    memset(&ms, 0, sizeof(ms));
    strncpy(ms.query_raw, query, sizeof(ms.query_raw) - 1);
    music_norm(query, ms.query_norm, sizeof(ms.query_norm));

    if (ms.query_raw[0] == '\0' && ms.query_norm[0] == '\0')
        return -1;

    music_scan_dir(MUSIC_ROOT, 0, &ms);

    if (out_matches)
        *out_matches = ms.matches;
    if (ms.matches == 0 || ms.best_path[0] == '\0')
        return -1;

    snprintf(out_path, path_sz, "%s", ms.best_path);
    if (out_name)
        snprintf(out_name, name_sz, "%s", ms.best_name);
    return 0;
}

/* 去掉扩展名, 只留歌名供回复用(如 "宋冬野 - 董小姐") */
static void music_title(const char *file, char *out, size_t out_sz)
{
    snprintf(out, out_sz, "%s", file);
    char *dot = strrchr(out, '.');
    if (dot && dot != out)
        *dot = '\0';
}

/* 歌单收集的累积器: 同样靠"MCP 单线程调用"这个前提静态化 */
static char (*g_list_names)[96];
static int g_list_max;
static int g_list_count;
static int g_list_total;

static void music_list_dir(const char *dir, int depth)
{
    if (depth > 3)
        return;

    DIR *d = opendir(dir);
    if (!d)
        return;

    struct dirent *ent;
    while ((ent = readdir(d)) != NULL)
    {
        if (ent->d_name[0] == '.')
            continue;
        if (strncmp(ent->d_name, "System Volume", 13) == 0)
            continue;

        char path[640];
        snprintf(path, sizeof(path), "%s/%s", dir, ent->d_name);
        struct stat st;
        if (stat(path, &st) != 0)
            continue;
        if (S_ISDIR(st.st_mode))
        {
            music_list_dir(path, depth + 1);
            continue;
        }
        if (!audio_ext_ok(ent->d_name))
            continue;

        g_list_total++;
        if (g_list_count >= g_list_max)
            continue;
        music_title(ent->d_name, g_list_names[g_list_count], 96);
        g_list_count++;
    }
    closedir(d);
}

/**
 * @brief 列出卡里前 N 首歌名(供"你会唱什么歌"类提问)
 * @return 收集到的条数, 同时把总曲目数写入 out_total
 */
static int card_list_tracks(char out_names[][96], int max, int *out_total)
{
    g_list_names = out_names;
    g_list_max = max;
    g_list_count = 0;
    g_list_total = 0;

    music_list_dir(MUSIC_ROOT, 0);

    if (out_total)
        *out_total = g_list_total;
    return g_list_count;
}

static int exec_tool(mcp_handler_t *mcp, const char *name, const char *args_json, size_t args_len, char *result, int result_size)
{
    /* 获取设备状态：音量、亮度、充电状态、电池、CPU负载、内存 */
    if (strcmp(name, "self.get_device_status") == 0)
    {
        int vol = 0, charge_st = 0, battery = 0;
        if (mcp->sound_get_sys_volume)
            vol = mcp->sound_get_sys_volume();
        if (mcp->power_get_charge_status)
            mcp->power_get_charge_status(&charge_st);
        if (mcp->power_get_battery_cap)
            battery = mcp->power_get_battery_cap();

        int mem_total = read_proc_int("/proc/meminfo", "MemTotal");
        int mem_free = read_proc_int("/proc/meminfo", "MemFree");
        int cached = read_proc_int("/proc/meminfo", "Cached");

        char loadbuf[64] = "";
        FILE *lf = fopen("/proc/loadavg", "r");
        if (lf)
        {
            fgets(loadbuf, sizeof(loadbuf), lf);
            fclose(lf);
        }
        char *sp = strchr(loadbuf, ' ');
        if (sp)
            *sp = '\0';

        int mem_used_kb = (mem_total > 0 && mem_free >= 0) ? (mem_total - mem_free - (cached > 0 ? cached : 0)) : 0;
        int vol_pct = (vol >= 0 && vol <= 40) ? vol * 100 / 40 : 0;

        snprintf(result, result_size,
                 "volume=%d%% charging=%s battery=%d%% cpu_load=%s mem_used=%dKB mem_free=%dKB mem_total=%dKB",
                 vol_pct, charge_st ? "yes" : "no", battery,
                 loadbuf[0] ? loadbuf : "N/A",
                 mem_used_kb, mem_free >= 0 ? mem_free : 0, mem_total >= 0 ? mem_total : 0);
        return 0;
    }

    if (strcmp(name, "self.audio_speaker.volume_up") == 0)
    {
        int vol = 0;
        if (mcp->sound_get_sys_volume)
            vol = mcp->sound_get_sys_volume();
        int steps = (vol < 40) ? 2 : 0;
        int ret = -1;
        if (steps > 0)
            ret = inject_key_repeat(INJECT_KEY_VOLUP, steps);
        if (ret < 0 && mcp->sound_set_sys_volume && vol < 40)
        {
            mcp->sound_set_sys_volume(vol + 2);
            PLOG_I("MCP", "volume_up: 按键注入失败, 后备sound_set %d->%d", vol, vol + 2);
        }
        else
        {
            PLOG_I("MCP", "volume_up: 按键注入%d步 (vol=%d)", steps, vol);
        }
        snprintf(result, result_size, "volume up (%d->%d)", vol, vol < 40 ? vol + 2 : vol);
        return 0;
    }

    if (strcmp(name, "self.audio_speaker.volume_down") == 0)
    {
        int vol = 0;
        if (mcp->sound_get_sys_volume)
            vol = mcp->sound_get_sys_volume();
        int steps = (vol > 0) ? 2 : 0;
        int ret = -1;
        if (steps > 0)
            ret = inject_key_repeat(INJECT_KEY_VOLDOWN, steps);
        if (ret < 0 && mcp->sound_set_sys_volume && vol > 0)
        {
            mcp->sound_set_sys_volume(vol - 2);
            PLOG_I("MCP", "volume_down: 按键注入失败, 后备sound_set %d->%d", vol, vol - 2);
        }
        else
        {
            PLOG_I("MCP", "volume_down: 按键注入%d步 (vol=%d)", steps, vol);
        }
        snprintf(result, result_size, "volume down (%d->%d)", vol, vol > 0 ? vol - 2 : vol);
        return 0;
    }

    if (strcmp(name, "self.reboot") == 0)
    {
        snprintf(result, result_size, "rebooting");
        PLOG_I("MCP", "收到重启请求");
        platform_power_reboot();
        return 0;
    }

    /* 关机 */
    if (strcmp(name, "self.poweroff") == 0)
    {
        /* Q4/R-03: 走原生 MSG_SHORTCUT_POWER 动画关机链(P3/M1 §8), 弃 system("poweroff")
         * 注: 不播任何预置语音——原生关机动画链零播报(launcher 反汇编实证),
         * 旧代码误调 sound_tts_play(10), 而 id=10 实为低电提醒语音
         * "小主人我快没电了"(Package.dat/tts_10.mp3, 5.8s), 关机时会
         * 误播低电提醒(2026-08-30 实机实测) */
        snprintf(result, result_size, "powering off");
        PLOG_I("MCP", "收到关机请求");
        platform_power_shutdown_elegant();
        return 0;
    }

    /* 每日使用时长状态（§四, 只读; 配置键真库接口为 get_config(C1 §5)） */
    if (strcmp(name, "self.limit_info") == 0)
    {
        long spent = use_limit_spent_sec();
        int locked = use_limit_is_locked();
        int enable = use_limit_get_enable();
        int minutes = use_limit_get_minutes();
        long delay = use_limit_delay_until();

        if (!enable)
        {
            snprintf(result, result_size,
                     "今日已使用%d分钟。每日使用时长限制当前未开启。",
                     (int)(spent / 60));
        }
        else if (locked)
        {
            snprintf(result, result_size,
                     "今日使用时长已用完，已使用%d分钟，上限%d分钟，现在是锁定状态。",
                     (int)(spent / 60), minutes);
        }
        else if (minutes > 0)
        {
            long remain = (long)minutes * 60 - spent;
            if (remain < 0)
                remain = 0; /* 延迟窗口内: 已超限但豁免中 */
            snprintf(result, result_size,
                     "今日已使用%d分钟，上限%d分钟，还剩%d分钟%s。",
                     (int)(spent / 60), minutes, (int)(remain / 60),
                     delay > 0 ? "（临时延长中）" : "");
        }
        else
        {
            snprintf(result, result_size,
                     "今日已使用%d分钟。每日使用时长限制未设置上限。",
                     (int)(spent / 60));
        }
        /* 时段限制状态附加 */
        if (use_limit_out_of_span())
        {
            int nlen = strlen(result);
            snprintf(result + nlen, result_size - nlen, "现在不在允许使用的时段哦。");
        }
        PLOG_I("MCP", "limit_info: enable=%d min=%d spent=%lds locked=%d",
               enable, minutes, spent, locked);
        return 0;
    }

    /* 每日时长临时延迟: "再延长10分钟" (名字后缀带分钟数, 同 screen_off_set 模式)
     * 家长开关 USE_LIMIT_DELAY_TOOL 控制, 默认关闭(防孩子语音绕过限制) */
    if (strncmp(name, "self.limit_delay ", 18) == 0)
    {
        if (!use_limit_delay_tool_enabled())
        {
            snprintf(result, result_size,
                     "延长使用时间的功能没有开启，请让爸爸妈妈在设置里打开哦");
            PLOG_I("MCP", "limit_delay 被拒: 语音延迟工具未开启");
            return 0;
        }
        int mins = atoi(name + 18);
        if (mins <= 0 || mins > 720)
        {
            snprintf(result, result_size, "延长时间须为1到720分钟");
            return 0;
        }
        long until = use_limit_request_delay(mins);
        (void)until;
        snprintf(result, result_size,
                 "好的，已延长使用时间%d分钟", mins);
        PLOG_I("MCP", "limit_delay %d分钟, 到期epoch=%ld", mins, until);
        return 0;
    }

    /* 主动息屏: 立即灭屏, 交流不受影响(§八③延伸, 2026-08-30) */
    if (strcmp(name, "self.screen_off_now") == 0)
    {
        int r = display_ctrl_manual_off();
        snprintf(result, result_size,
                 r == 0 ? "好的，屏幕已关闭，随时可以聊天" : "屏幕当前已是关闭状态");
        PLOG_I("MCP", "screen_off_now: ret=%d", r);
        return 0;
    }

    /* 主动亮屏: 手动息屏后语音唤醒屏幕(2026-08-30) */
    if (strcmp(name, "self.screen_on_now") == 0)
    {
        int r = display_ctrl_manual_on();
        snprintf(result, result_size,
                 r == 0 ? "好的，屏幕已打开" : "屏幕现在就是亮着的");
        PLOG_I("MCP", "screen_on_now: ret=%d", r);
        return 0;
    }

    /* 会话域息屏秒数设置（§八③, 形如 "self.screen_off_set 30"） */
    if (strncmp(name, "self.screen_off_set ", 20) == 0)
    {
        extern void display_ctrl_reload_config(void);
        int sec = atoi(name + 20);
        if (sec < 0) sec = 0;
        char _v[16];
        snprintf(_v, sizeof(_v), "%d", sec);
        set_config("SCREEN_OFF_IDLE_SEC", _v, strlen(_v));
        sync_config();
        display_ctrl_reload_config();
        snprintf(result, result_size, "screen-off idle seconds = %d%s",
                 sec, sec > 0 ? "" : " (disabled)");
        PLOG_I("MCP", "screen_off_set(%d)", sec);
        return 0;
    }

    /* 获取系统信息 */
    if (strcmp(name, "self.get_system_info") == 0)
    {
        int vol = 0, charge_st = 0, battery = 0;
        if (mcp->sound_get_sys_volume)
            vol = mcp->sound_get_sys_volume();
        if (mcp->power_get_charge_status)
            mcp->power_get_charge_status(&charge_st);
        if (mcp->power_get_battery_cap)
            battery = mcp->power_get_battery_cap();

        snprintf(result, result_size,
                 "xiaozhi-assistant P5 | vol=%d/40 chg=%d bat=%d%%",
                 vol, charge_st, battery);
        return 0;
    }

    /* 清理垃圾文件和缓存 */
    if (strcmp(name, "self.clean_junk") == 0)
    {
        int freed_kb = 0;

        /* 清理/tmp目录下的日志和临时文件 */
        DIR *d = opendir("/tmp");
        if (d)
        {
            struct dirent *ent;
            char path[320];
            while ((ent = readdir(d)) != NULL)
            {
                if (ent->d_name[0] == '.')
                    continue;
                if (strstr(ent->d_name, "log.") || strstr(ent->d_name, ".log") ||
                    strstr(ent->d_name, ".tmp") || strstr(ent->d_name, ".bak") ||
                    strstr(ent->d_name, "core."))
                {
                    snprintf(path, sizeof(path), "/tmp/%s", ent->d_name);
                    struct stat st;
                    if (stat(path, &st) == 0 && S_ISREG(st.st_mode))
                    {
                        freed_kb += (int)(st.st_size / 1024);
                        unlink(path);
                        PLOG_I("MCP", "已清理 %s (%lld 字节)", path, (long long)st.st_size);
                    }
                }
            }
            closedir(d);
        }

        /* 释放系统页面缓存 */
        int mem_free_before = read_proc_int("/proc/meminfo", "MemFree");

        system("echo 3 > /proc/sys/vm/drop_caches 2>/dev/null");

        int mem_free_after = read_proc_int("/proc/meminfo", "MemFree");
        int reclaimed = (mem_free_after >= 0 && mem_free_before >= 0) ? (mem_free_after - mem_free_before) : 0;

        snprintf(result, result_size,
                 "cleaned %dKB from tmp files, cache dropped, mem reclaimed ~%dKB",
                 freed_kb, reclaimed > 0 ? reclaimed : 0);
        return 0;
    }

    /* 列出所有可用的MCP工具 */
    if (strcmp(name, "self.get_mcp_tools") == 0)
    {
        /* 只是"你有哪些工具"的兜底答复, 权威清单是 tools/list。用紧凑写法
         * 才能在 512 字节内列全 —— 原先的长描述在 512 处被截断, 尾部工具
         * (含屏控/关机)从来没被报出来过 */
        snprintf(result, result_size,
                 "tools(15): get_device_status, audio_speaker.volume_up, "
                 "audio_speaker.volume_down, get_system_info, clean_junk, "
                 "get_mcp_tools, reboot, poweroff, limit_info, limit_delay N, "
                 "screen_off_now, screen_on_now, play_local_music NAME(播放卡里的歌), "
                 "stop_music(停止播放), get_music_list(有哪些歌)");
        return 0;
    }

    /* ---- SD 卡本地音乐 ---- */

    /* 播放卡里的歌: "self.play_local_music 挪威的森林"
     * 云端有把参数拼在工具名后缀的既有约定(同 self.limit_delay), 这里同时
     * 兼容标准 arguments 形式 {"name":"..."}, 两种写法都能吃 */
    if (strncmp(name, "self.play_local_music", 21) == 0 &&
        (name[21] == '\0' || name[21] == ' '))
    {
        char qbuf[256] = {0};
        const char *query = NULL;

        if (name[21] == ' ')
            query = name + 22;
        if ((!query || query[0] == '\0') && args_json && args_len > 0)
        {
            if (find_string(args_json, args_len, "name", qbuf, sizeof(qbuf)))
                query = qbuf;
            /* 没带 arguments 时 args_json 就是整条报文, 里面第一个 "name"
             * 恰好是工具名自己 —— 抓到自己不算查询, 否则会去卡里找一首
             * 叫 self.play_local_music 的歌 */
            if (query == qbuf && strncmp(qbuf, "self.", 5) == 0)
                query = NULL;
        }
        if (!query || query[0] == '\0')
        {
            snprintf(result, result_size,
                     "想听哪一首呀? 说\"播放挪威的森林\"这样告诉我就行");
            return 0;
        }

        char path[512] = {0};
        char file[160] = {0};
        char title[160] = {0};
        int matches = 0;

        if (card_find_track(query, path, sizeof(path), file, sizeof(file),
                            &matches) != 0)
        {
            snprintf(result, result_size, "卡里没找到\"%s\"这首歌哦", query);
            PLOG_I("MCP", "play_local_music 未命中: %s", query);
            return 0;
        }

        music_title(file, title, sizeof(title));
        if (platform_music_play(path) != 0)
        {
            snprintf(result, result_size,
                     "找到《%s》了, 可是放不出来, 可能这个格式不支持", title);
            PLOG_W("MCP", "play_local_music 起播失败: %s", path);
            return 0;
        }

        if (matches > 1)
            snprintf(result, result_size,
                     "好的, 正在播放《%s》(卡里有%d首相似的)", title, matches);
        else
            snprintf(result, result_size, "好的, 正在播放《%s》", title);

        PLOG_I("MCP", "play_local_music: %s (%s) 命中%d首", title, path, matches);
        return 0;
    }

    /* 停止音乐: "别唱了/关掉音乐" */
    if (strcmp(name, "self.stop_music") == 0)
    {
        if (!platform_music_is_playing())
        {
            snprintf(result, result_size, "现在没有在放歌呀");
            return 0;
        }
        int r = platform_music_stop();
        snprintf(result, result_size,
                 r == 0 ? "好的, 音乐停下了" : "没停下来, 我再试试");
        PLOG_I("MCP", "stop_music: ret=%d", r);
        return 0;
    }

    /* 歌单: "你会唱什么歌/有哪些歌" */
    if (strcmp(name, "self.get_music_list") == 0)
    {
        char names[MUSIC_LIST_MAX][96];
        int total = 0;
        int n = card_list_tracks(names, MUSIC_LIST_MAX, &total);

        if (total == 0)
        {
            snprintf(result, result_size,
                     "卡里还没有歌哦, 让爸爸妈妈存一些进来吧");
            return 0;
        }
        int len = snprintf(result, result_size, "卡里一共%d首, 比如: ", total);
        for (int i = 0; i < n; i++)
        {
            /* 追加前先记位置: snprintf 返回值 >= 剩余空间说明被截断, 直接
             * 回滚整条 —— 切在多字节字符中间会产生非法 UTF-8, 云端解析
             * 失败会直接断连, 宁可少报一首也不能报半截 */
            int snap = len;
            int w = snprintf(result + len, result_size - len, "%s%s",
                             i == 0 ? "" : "、", names[i]);
            if (w <= 0 || w >= result_size - len)
            {
                len = snap;
                result[len] = '\0';
                break;
            }
            len += w;
        }
        PLOG_I("MCP", "get_music_list: total=%d shown=%d", total, n);
        return 0;
    }

    snprintf(result, result_size, "unknown tool: %s", name);
    return -1;
}

/**
 * @brief 处理MCP/IoT消息
 * @param mcp MCP处理器实例指针
 * @param json JSON消息字符串
 * @param len JSON消息长度
 *
 * 支持的消息类型：
 * - mcp: MCP协议消息（tools/call、tools/list、initialize等）
 * - iot: IoT设备控制消息（批量执行设备命令）
 */
void mcp_handler_process_message(mcp_handler_t *mcp, const char *json, size_t len)
{
    if (!mcp || !json || len == 0)
        return;

    char type_str[64] = {0};
    find_string(json, len, "type", type_str, sizeof(type_str));

    if (strcmp(type_str, "mcp") == 0)
    {
        /* 解析MCP消息的payload部分 */
        const char *payload_start = (const char *)memmem(json, len, "\"payload\"", 9);
        if (!payload_start)
        {
            PLOG_W("MCP", "MCP消息缺少payload");
            return;
        }
        const char *p = payload_start + 9;
        while (p < json + len && (*p == ' ' || *p == ':' || *p == '\t'))
            p++;
        if (p >= json + len || *p != '{')
            return;

        size_t payload_len = len - (p - json);
        char method[128] = {0};
        find_string(p, payload_len, "method", method, sizeof(method));

        int64_t id = find_int(p, payload_len, "id", -1);

        if (strcmp(method, "tools/call") == 0)
        {
            /* 处理工具调用请求 */
            const char *params_start = (const char *)memmem(p, payload_len, "\"params\"", 8);
            if (!params_start)
            {
                send_mcp_error(mcp, id, -32602, "missing params");
                return;
            }
            const char *pp = params_start + 8;
            while (pp < p + payload_len && (*pp == ' ' || *pp == ':' || *pp == '\t'))
                pp++;
            if (pp >= p + payload_len || *pp != '{')
                return;

            /* 解析工具名称和参数 */
            size_t params_len = payload_len - (pp - p);
            char tool_name[128] = {0};
            find_string(pp, params_len, "name", tool_name, sizeof(tool_name));

            /* 解析arguments对象 */
            const char *args_start = NULL;
            size_t args_len = 0;
            const char *a = (const char *)memmem(pp, params_len, "\"arguments\"", 11);
            if (a)
            {
                a += 11;
                while (a < pp + params_len && (*a == ' ' || *a == ':' || *a == '\t'))
                    a++;
                if (a < pp + params_len && *a == '{')
                {
                    args_start = a;
                    /* 通过括号深度匹配找到arguments对象的结束位置 */
                    const char *end = a;
                    int depth = 1;
                    while (end < pp + params_len && depth > 0)
                    {
                        if (*end == '{')
                            depth++;
                        else if (*end == '}')
                            depth--;
                        end++;
                    }
                    args_len = end - a;
                }
            }

            if (tool_name[0] == '\0')
            {
                send_mcp_error(mcp, id, -32602, "missing tool name");
                return;
            }

            /* 执行工具并返回结果 */
            char result[512];
            int ret = exec_tool(mcp, tool_name,
                                args_start ? args_start : json,
                                args_start ? args_len : len,
                                result, sizeof(result));

            PLOG_I("MCP", "工具=%s ID=%lld 结果=%s", tool_name, (long long)id, result);

            if (ret == 0)
            {
                send_mcp_response(mcp, id, result);
            }
            else
            {
                send_mcp_error(mcp, id, -32603, result);
            }
        }
        else if (strcmp(method, "tools/list") == 0)
        {
            /* 返回可用工具列表 */
            PLOG_I("MCP", "tools/list 请求, ID=%lld", (long long)id);
            if (mcp->send_json)
            {
                /* 11 个工具的长描述实测逼近 5K(2026-08-30 事故: 5120 截断
                 * 产生非法 JSON, 云端解析失败即断连 → "唤醒后秒退"),
                 * 扩到 8192 并加截断熔断日志 */
                char json[8192];
                int n = snprintf(json, sizeof(json),
                                 "{\"type\":\"mcp\",\"payload\":{\"jsonrpc\":\"2.0\",\"id\":%lld,"
                                 "\"result\":{\"tools\":["
                                 "{\"name\":\"self.get_device_status\",\"description\":\"Device status: volume, battery, charging, CPU, memory. 问设备状态/电量/音量\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
                                 "{\"name\":\"self.audio_speaker.volume_up\",\"description\":\"Volume up one step, native volume bar shown. 大点声/调大音量\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
                                 "{\"name\":\"self.audio_speaker.volume_down\",\"description\":\"Volume down one step, native volume bar shown. 小点声/调小音量\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
                                 "{\"name\":\"self.get_system_info\",\"description\":\"System info: version, volume, battery. 查版本/系统信息\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
                                 "{\"name\":\"self.clean_junk\",\"description\":\"Clean temp files and caches to free memory. 清理垃圾/清理内存\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
                                 "{\"name\":\"self.get_mcp_tools\",\"description\":\"List all device MCP tools. 有哪些工具\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
                                 "{\"name\":\"self.reboot\",\"description\":\"Restart device. ONLY for 重启/重新启动, NOT for 关机 (use self.poweroff).\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}},\"annotations\":{\"audience\":[\"user\"]}},"
                                 "{\"name\":\"self.limit_info\",\"description\":\"Query today's usage time: used/limit/remaining minutes. 今天用了多久/还剩多久.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
                                 "{\"name\":\"self.limit_delay\",\"description\":\"Extend usage N minutes, needs parent enable. 延长时间/再玩N分钟. Append minutes: self.limit_delay 10\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
                                 "{\"name\":\"self.screen_off_now\",\"description\":\"Turn off screen now, voice chat continues. 关屏幕/息屏. Touch wakes screen.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
                                 "{\"name\":\"self.screen_on_now\",\"description\":\"Turn the screen back on after it was turned off. Use when user says 亮屏/打开屏幕/把屏幕点亮.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
                                 "{\"name\":\"self.play_local_music\",\"description\":\"Play a song stored on the device SD card. USE THIS for 播放本地歌曲/听儿歌/放首歌/来一首X/放点音乐. Append the song name after a space: self.play_local_music 挪威的森林\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"name\":{\"type\":\"string\",\"description\":\"song name or a keyword from it\"}}}},"
                                 "{\"name\":\"self.stop_music\",\"description\":\"Stop the local song currently playing. 停止播放/别唱了/关掉音乐/安静一下\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
                                 "{\"name\":\"self.get_music_list\",\"description\":\"List the songs available on the SD card. 有什么歌/会唱什么歌/歌单/能放哪些歌\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
                                 "{\"name\":\"self.poweroff\",\"description\":\"Shut down device with native animation, for 关机/关闭/不玩了/睡觉. NOT for 重启 (use self.reboot).\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}},\"annotations\":{\"audience\":[\"user\"]}}"
                                 "]}}}",
                                 (long long)id);
                if (n >= (int)sizeof(json) - 1)
                    PLOG_E("MCP", "tools/list 响应被截断(%d>=%d), JSON 非法!", n, (int)sizeof(json));
                PLOG_I("MCP", "tools/list 响应 %d 字节", n);
                mcp->send_json(json, n, mcp->user_data);
            }
        }
        else if (strcmp(method, "initialize") == 0)
        {
            /* MCP协议初始化响应 */
            PLOG_I("MCP", "初始化: 协议版本=2024-11-05");
            if (mcp->send_json)
            {
                char json[512];
                int n = snprintf(json, sizeof(json),
                                 "{\"type\":\"mcp\",\"payload\":{\"jsonrpc\":\"2.0\",\"id\":%lld,"
                                 "\"result\":{\"protocolVersion\":\"2024-11-05\","
                                 "\"capabilities\":{\"tools\":{}},"
                                 "\"serverInfo\":{\"name\":\"xiaozhi-assistant\",\"version\":\"P5\"}}}}",
                                 (long long)id);
                mcp->send_json(json, n, mcp->user_data);
            }
        }
        else if (strcmp(method, "notifications/initialized") == 0)
        {
            /* 服务器初始化完成通知 */
            PLOG_I("MCP", "服务器初始化完成通知");
        }
        else
        {
            PLOG_W("MCP", "未知方法: %s", method);
        }
    }
    else if (strcmp(type_str, "iot") == 0)
    {
        /* 处理IoT设备控制消息 */
        PLOG_I("MCP", "IoT消息: %.*s", (int)(len > 200 ? 200 : len), json);

        /* 解析commands数组 */
        const char *cmd_start = (const char *)memmem(json, len, "\"commands\"", 10);
        if (!cmd_start)
            return;
        const char *c = cmd_start + 10;
        while (c < json + len && (*c == ' ' || *c == ':' || *c == '\t'))
            c++;
        if (c >= json + len || *c != '[')
            return;

        /* 找到数组结束位置 */
        const char *arr_end = c;
        int depth = 1;
        while (arr_end < json + len && depth > 0)
        {
            if (*arr_end == '[')
                depth++;
            else if (*arr_end == ']')
                depth--;
            arr_end++;
        }

        /* 逐个解析并执行命令 */
        const char *item = c + 1;
        while (item < arr_end - 1)
        {
            while (item < arr_end - 1 && (*item == ' ' || *item == ',' || *item == '\n' || *item == '\t'))
                item++;
            if (item >= arr_end - 1 || *item != '{')
                break;

            /* 通过括号深度匹配找到命令对象的结束位置 */
            const char *item_end = item;
            int item_depth = 1;
            while (item_end < arr_end - 1 && item_depth > 0)
            {
                if (*item_end == '{')
                    item_depth++;
                else if (*item_end == '}')
                    item_depth--;
                item_end++;
            }
            size_t item_len = item_end - item;

            /* 提取命令名称并执行 */
            char cmd_name[128] = {0};
            find_string(item, item_len, "name", cmd_name, sizeof(cmd_name));

            if (cmd_name[0])
            {
                char result[256];
                exec_tool(mcp, cmd_name, item, item_len, result, sizeof(result));
            }
            item = item_end;
        }
    }
}
