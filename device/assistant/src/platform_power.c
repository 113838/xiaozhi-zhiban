/**
 * @file platform_power.c
 * @brief 平台电源/音效封装实现（白名单隔离层，见 platform_power.h）
 */
#include "platform_power.h"
#include "plog.h"
#include "reverse/applib_api.h" /* broadcast_msg */

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <pthread.h>
#include <string.h>

/* ---- libmsg_server_api: sound_tts_play(id) ------------------------------- */

typedef int (*snd_tts_fn_t)(int id);

static snd_tts_fn_t load_sound_tts_play(void)
{
    static snd_tts_fn_t fn;
    static int resolved;

    if (!resolved)
    {
        resolved = 1;
        void *h = dlopen("libmsg_server_api.so", RTLD_NOW | RTLD_LAZY);
        if (h)
        {
            fn = (snd_tts_fn_t)dlsym(h, "sound_tts_play");
        }
        if (!fn)
            PLOG_W("PW", "sound_tts_play 不可用: %s", h ? dlerror() : "dlopen failed");
    }
    return fn;
}

void platform_tts_play(int id)
{
    if (id < 0)
        return;

    snd_tts_fn_t fn = load_sound_tts_play();
    if (fn)
    {
        /* 返回值语义未逆向确认, 但必须记录: 占位音是触限回退的最后
         * 一道提示, 静默失败只能靠听感发现(2026-10-09 23:42 事故) */
        int ret = fn(id);
        PLOG_I("PW", "tts_play(%d) -> %d", id, ret);
    }
}

/* ---- libmusic_player_api: 本地音频文件播放 (原生 music_player 服务) ----
 * ABI 依据 M2 §5.1/§11.5 + alarm_play.so 调用序列印证:
 *   mp_open() 无参返回 handle (内部 start_service("music_player")+RPC 1000)
 *   mp_set_file(handle, url) / mp_play / mp_stop / mp_close(handle)
 *   mp_get_cur_time / mp_get_total_time 返回值即秒
 * 红线: 只经库函数调用, 绝不发裸 RPC(1001 close 裸发曾致服务死亡→整机重启) */

typedef void *(*mp_open_fn)(void);
typedef int (*mp_handle_fn)(void *);
typedef int (*mp_set_file_fn)(void *, const char *);
typedef int (*mp_time_fn)(void *);

/* 提示音播放中标志: 起播成功置位, 播完线程清零, use_limit 据此
 * 在播放期+播后冷却窗内静默拦截唤醒(提示音人声被 ASR 误判自我触发) */
static volatile int g_media_playing = 0;

int platform_media_is_playing(void)
{
    return g_media_playing;
}

/* music_player 符号缓存: 进程内首次播放时解析一次, 后续复用 */
static void *s_mp_lib;
static mp_open_fn s_f_open;
static mp_set_file_fn s_f_set;
static mp_handle_fn s_f_play, s_f_stop, s_f_close;
static mp_time_fn s_f_cur;

static int mp_api_resolve(void)
{
    if (s_f_open)
        return 0;
    s_mp_lib = dlopen("libmusic_player_api.so", RTLD_NOW);
    if (!s_mp_lib)
    {
        PLOG_W("PW", "libmusic_player_api 加载失败: %s", dlerror());
        return -1;
    }
    s_f_open = (mp_open_fn)dlsym(s_mp_lib, "mp_open");
    s_f_set = (mp_set_file_fn)dlsym(s_mp_lib, "mp_set_file");
    s_f_play = (mp_handle_fn)dlsym(s_mp_lib, "mp_play");
    s_f_stop = (mp_handle_fn)dlsym(s_mp_lib, "mp_stop");
    s_f_close = (mp_handle_fn)dlsym(s_mp_lib, "mp_close");
    s_f_cur = (mp_time_fn)dlsym(s_mp_lib, "mp_get_cur_time");
    /* mp_get_total_time 已不用: 该值对 16kHz 单声道 mp3 偏短(4.0s 报 3.5s),
     * 详见 media_play_thread 停滞检测注释 */
    if (!s_f_open || !s_f_set || !s_f_play || !s_f_stop || !s_f_close)
    {
        PLOG_W("PW", "music_player API 符号缺失");
        s_f_open = NULL;
        return -1;
    }
    return 0;
}

typedef struct
{
    void *mp;    /* music_player handle */
    char *path;  /* 仅播完日志用 */
} mp_play_ctx_t;

static void *media_play_thread(void *arg)
{
    mp_play_ctx_t *ctx = (mp_play_ctx_t *)arg;
    /* 轮询播完(纯停滞检测, 30s 超时兜底):
     * 不用 cur>=total 判定——music_player 对 16kHz 单声道 mp3 报的
     * total 偏短(实测 4.0s 文件报 ~3.5s), 到 total 即 stop 会截掉
     * 末尾 ~0.5s, 末字戛然而止(2026-08-31 实测事故). 改等播放位置
     * 真正停滞(播完引擎归位): cur 连续 3 轮(1.5s)不变视为播完.
     * 启动期(cur 尚为 0)不许停滞退出, 防未播先停 */
    int prev_cur = -1;
    int stagnant = 0;
    for (int i = 0; i < 60; i++)
    {
        usleep(500 * 1000);
        if (!s_f_cur)
            continue;
        int cur = s_f_cur(ctx->mp);
        stagnant = (cur == prev_cur) ? stagnant + 1 : 0;
        prev_cur = cur;
        if (stagnant >= 3 && (cur > 0 || i >= 6))
            break;
    }
    s_f_stop(ctx->mp);
    s_f_close(ctx->mp); /* 内含 stop_service, music_player 进程随之退出 */
    g_media_playing = 0;
    PLOG_I("PW", "提示音播完: %s", ctx->path);
    free(ctx->path);
    free(ctx);
    return NULL;
}

int platform_media_play_file(const char *path)
{
    if (!path || access(path, R_OK) != 0)
        return -1;
    if (mp_api_resolve() != 0)
        return -1;

    /* 同步起播: 返回 0 = 确已出声。此前整个流程跑在 detached 线程里,
     * dlopen/mp_open/set_file/play 任一失败都只在线程内打 WARN 就退出,
     * 调用方照样拿到 0 且不再回退占位音——应播提示音的场合全静默
     * (2026-10-09 事故形态)。可失败步骤必须放调用线程 */
    void *mp = s_f_open();
    if (!mp)
    {
        PLOG_W("PW", "mp_open 失败: %s", path);
        return -1;
    }
    /* music_player URL 校验要求 file:// 前缀(M2 §5.3: check_url 家族) */
    char url[1100];
    snprintf(url, sizeof(url), "file://%s", path);
    /* 返回值语义(反汇编 0xa70): set_file 成功返回 strlen(url)(>0), 失败 -1;
     * play/stop 失败返回负数 */
    if (s_f_set(mp, url) < 0 || s_f_play(mp) < 0)
    {
        PLOG_W("PW", "mp_set_file/mp_play 失败: %s", path);
        s_f_close(mp);
        return -1;
    }
    PLOG_I("PW", "播放提示音: %s", path);
    g_media_playing = 1;

    mp_play_ctx_t *ctx = (mp_play_ctx_t *)malloc(sizeof(*ctx));
    if (!ctx)
        goto fail_stop;
    ctx->mp = mp;
    ctx->path = strdup(path);
    if (!ctx->path)
    {
        free(ctx);
        goto fail_stop;
    }

    pthread_t tid;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 32 * 1024);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&tid, &attr, media_play_thread, ctx) != 0)
    {
        pthread_attr_destroy(&attr);
        free(ctx->path);
        free(ctx);
        goto fail_stop;
    }
    pthread_attr_destroy(&attr);
    return 0;

fail_stop:
    s_f_stop(mp);
    s_f_close(mp);
    g_media_playing = 0;
    return -1;
}

/* ---- 本地音乐播放 (SD 卡长音轨) ----
 * 复用上面的 mp_* 符号缓存, 但生命期模型与提示音完全不同: 提示音的监控
 * 线程最多 30s 必退, 播完即 stop+close; 音乐要一直占着 music_player 服务
 * 直到播完或被叫停, 否则每首歌都只能响 30 秒。故这里单独维护一条播完
 * 监控线程。
 *
 * 句柄不随曲目来去: music_player 是开机常驻服务(实测 RSS 20MB, 与 launcher
 * 同批拉起), 句柄首次打开后一直留着, 换曲/停播都只发 mp_stop。之前按曲目
 * open+close 的写法, 等于每首歌都把一个 20MB 常驻进程杀掉再拉起; 一旦注销
 * 不彻底, /dev/shm/app_running_list 留条目就会 applib_init EEXIST, 整机都
 * 得重启(2026-12-13 实机: 语音播歌后进原生播放器卡死)。
 * 红线同上: 只经库函数调用, 绝不发裸 RPC(1001 close 裸发曾致服务死亡)。 */

static volatile int g_music_playing = 0;
static pthread_mutex_t g_music_mu = PTHREAD_MUTEX_INITIALIZER;
static void *g_music_mp = NULL; /* 长期保活的句柄, 受 g_music_mu 保护 */
static char g_music_path[512] = {0};
/* 播放代号: 每次起播/停止 +1。监控线程只在"代号还是我那一次"时有效,
 * 用它代替原先的"句柄指针是否被换掉"——因为句柄现在不再换, 一直是同一个 */
static volatile unsigned g_music_gen = 0;

int platform_music_is_playing(void)
{
    return g_music_playing;
}

const char *platform_music_current(void)
{
    return g_music_path;
}

int platform_music_stop(void)
{
    if (mp_api_resolve() != 0)
        return -1;

    pthread_mutex_lock(&g_music_mu);
    void *mp = g_music_mp;
    g_music_gen++; /* 监控线程据此判断"已不归我管" */
    g_music_playing = 0;
    g_music_path[0] = '\0';
    pthread_mutex_unlock(&g_music_mu);

    if (!mp)
        return -1;

    /* 只 mp_stop, 不 mp_close。
     * music_player 是开机常驻服务(实测 RSS 20MB, 与 launcher 同批拉起),
     * 而 mp_close 内含 stop_service 会把它整个关掉:
     *   1) 播完一首歌就杀掉一个 20MB 的常驻进程, 下次使用还要重新拉起;
     *   2) 一旦因信号或注销不彻底在 /dev/shm/app_running_list 留下条目,
     *      后续拉起会撞 applib_init EEXIST, 只能整机重启恢复
     *      (2026-12-13 实测: 语音播歌后进原生播放器直接卡死)。
     * 故句柄长期保活, 停播只发 stop, 服务与句柄都不动。 */
    s_f_stop(mp);
    PLOG_I("PW", "音乐已停止");
    return 0;
}

/* 取可用句柄: 首次调用 mp_open, 之后一直复用。
 * 例外: 提示音那条老路径播完会 mp_close, 可能把服务连带关掉, 令本句柄失效;
 * 故调用方在 set_file 失败时须走到 music_handle_reset() 重开一次。 */
static void *music_handle_get_locked(void)
{
    if (!g_music_mp)
        g_music_mp = s_f_open();
    return g_music_mp;
}

static void music_handle_reset_locked(void)
{
    if (g_music_mp)
        s_f_close(g_music_mp); /* 句柄已失效, 这里 close 只是回收本地资源 */
    g_music_mp = NULL;
}

static void *music_monitor_thread(void *arg)
{
    unsigned my_gen = (unsigned)(size_t)arg;
    int prev = -1;
    int stagnant = 0;

    /* 40 分钟硬上限只是兜底: 真正退出条件有三个 —— 用户叫停、换曲、
     * 播放位置连续 6 秒不动(播完引擎归位)。不用 cur>=total 判定, 原因同
     * 提示音: music_player 报的 total 对部分文件偏短, 到点即停会截尾巴 */
    for (int i = 0; i < 2400; i++)
    {
        usleep(1000 * 1000);
        if (!s_f_cur)
            break;

        pthread_mutex_lock(&g_music_mu);
        if (g_music_gen != my_gen || !g_music_mp) /* 已停止或换曲 */
        {
            pthread_mutex_unlock(&g_music_mu);
            return NULL;
        }
        int cur = s_f_cur(g_music_mp); /* RPC 很短, 持锁调用以避开与 stop 的竞争 */
        pthread_mutex_unlock(&g_music_mu);

        if (cur == prev && cur > 0)
            stagnant++;
        else
            stagnant = 0;
        prev = cur;

        if (stagnant >= 6)
        {
            PLOG_I("PW", "音乐播完: %s", g_music_path);
            break;
        }
    }

    platform_music_stop();
    return NULL;
}

int platform_music_play(const char *path)
{
    if (!path || path[0] == '\0')
        return -1;
    if (access(path, R_OK) != 0)
    {
        PLOG_W("PW", "音乐文件不可读: %s", path);
        return -1;
    }
    if (mp_api_resolve() != 0)
        return -1;

    /* 先停旧曲: 同一时刻只允许一路音乐(只 stop, 不 close, 服务保活) */
    platform_music_stop();

    /* music_player 的 URL 校验要求 file:// 前缀(M2 §5.3 check_url 家族) */
    char url[1100];
    snprintf(url, sizeof(url), "file://%s", path);

    pthread_mutex_lock(&g_music_mu);
    void *mp = music_handle_get_locked();
    int r = mp ? s_f_set(mp, url) : -1;
    if (r < 0)
    {
        /* 句柄可能已被提示音那条老路径的 close 连带作废: 重开一次再试 */
        music_handle_reset_locked();
        mp = music_handle_get_locked();
        r = mp ? s_f_set(mp, url) : -1;
    }
    int pr = (r >= 0 && mp) ? s_f_play(mp) : -1;
    unsigned my_gen = ++g_music_gen;
    if (r < 0 || pr < 0)
    {
        g_music_playing = 0;
        g_music_path[0] = '\0';
        pthread_mutex_unlock(&g_music_mu);
        PLOG_W("PW", "音乐 mp_set_file/mp_play 失败: %s", path);
        return -1;
    }
    g_music_playing = 1;
    strncpy(g_music_path, path, sizeof(g_music_path) - 1);
    g_music_path[sizeof(g_music_path) - 1] = '\0';
    pthread_mutex_unlock(&g_music_mu);

    PLOG_I("PW", "音乐起播: %s", path);

    pthread_t tid;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 32 * 1024);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&tid, &attr, music_monitor_thread, (void *)(size_t)my_gen) != 0)
    {
        /* 起不来不影响出声, 只是播完不自动回收 —— 用户叫停仍可正常回收 */
        PLOG_W("PW", "音乐监控线程创建失败, 播完需手动停止");
    }
    pthread_attr_destroy(&attr);
    return 0;
}

/* ---- 优雅关机 ---- */

/**
 * 关机兜底线程：给原生动画链 12s 时窗(关机动画 + manager 杀应用)。
 * 正常关机会经由 manager 杀死本进程，该线程根本活不到执行 system()；
 * 一旦活着执行到说明优雅链路失效，硬关兜底。时窗不宜过短，否则会
 * 在动画播放中途 poweroff -f 打断动画(实测教训)。
 */
static void *shutdown_fallback_thread(void *arg)
{
    (void)arg;
    sleep(12);
    PLOG_W("PW", "优雅关机 12s 未生效, fallback poweroff -f");
    system("poweroff -f");
    return NULL;
}

/* 广播 MSG_SHORTCUT_POWER(63) 子码 200 —— 定时关机到期消息
 * (libsystime __systime_broadcast_msg2(63,200) 同款, P3 §5).
 * launcher 收到后: 先弹"定时关机"提示 msgbox(libcommonui
 * msgbox_proc_sys 0x1aeb8: msg63/子码200 → msgbox(40,5,7), 弹窗为
 * 定时关机链固有 UI, 无法从 sair 侧消除), 随后进关机场景播
 * shut_down.swf 动画, manager 杀应用后断电.
 * 已试路线对比(2026-08-30 实机):
 *   systime_set_timed_shutdown_time(1): 同样弹窗+动画(殊途同归 63,200)
 *   send_async_msg("launcher",[113]): 无弹窗但无动画(直接关)
 * 用户决策: 接受弹窗换取原生动画, 观感代价记录在案. */
int platform_power_shutdown_elegant(void)
{
    char msg[8];
    memset(msg, 0, sizeof(msg));
    *(int *)msg = 63;        /* MSG_SHORTCUT_POWER */
    *(int *)(msg + 4) = 200; /* 子码: 定时关机到期 */
    int ret = broadcast_msg(msg);
    PLOG_I("PW", "已广播 MSG_SHORTCUT_POWER(63,200), 弹窗+动画+关机 (ret=%d)", ret);

    pthread_t tid;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 24 * 1024);
    if (pthread_create(&tid, &attr, shutdown_fallback_thread, NULL) != 0)
        PLOG_W("PW", "fallback 线程创建失败");
    pthread_attr_destroy(&attr);
    return 0;
}

void platform_power_reboot(void)
{
    /* 原生无重启动画链（03 §8.3 仅关机有）；system("reboot") 即等价路径 */
    system("reboot");
}
