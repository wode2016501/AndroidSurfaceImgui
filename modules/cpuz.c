#include <stdio.h>
#include <unistd.h>
#include "anative_window_creator.h" // 把你贴的头文件改名成这个
#include <cmath>
#define COLOR_GREEN 0xFF00FF00  // 绿色
#define COLOR_WHITE 0xFFFFFFFF  // 白色
#define COLOR_BLACK 0xFF000000  // 黑色
#define COLOR_RED 0xFFFF0000    // 红色
#define COLOR_BLUE 0xFF0000FF   // 蓝色
#define COLOR_YELLOW 0xFFFFFF00 // 黄色
#define COLOR_CYAN 0xFF00FFFF   // 青色
#define COLOR_GRAY 0xFF808080   // 灰色（中等灰）
// 引入 FreeType
#include <ft2build.h>
#include FT_FREETYPE_H
#include <sys/sysinfo.h>
using namespace android;

int width = 280;
int height = 22;
char *buf = 0;
int bufs = 0;
FT_Library library;
FT_Face face;
static uint32_t utf8_next(const char *s, int *adv);
// 初始化字体 (确保只在 main 开始时调用一次)
/*
bool init_fontbak()
{
    if (FT_Init_FreeType(&library))
        return false;
    // 尽量选择 Roboto-Regular 这种轻量非中文字体，文件极小，内存几乎不增加
    if (FT_New_Face(library, "/system/fonts/Roboto-Regular.ttf", 0, &face))
    {
        return false;
    }
    // 窗口高度是 22，我们将字高设为 16 像素，留出上下边距
    FT_Set_Pixel_Sizes(face, 0, 16);
    return true;
}*/
bool init_font()
{
    if (FT_Init_FreeType(&library))
        return false;

    // 优先等宽字体，保证字符间距一致
    const char *font_paths[] = {
        "/system/fonts/DroidSansMono.ttf",
        "/system/fonts/RobotoMono-Regular.ttf",
        "/system/fonts/RobotoMono.ttf",
        "/system/fonts/Roboto-Regular.ttf", // 最后才回退到比例字体
        NULL};

    bool ok = false;
    for (int i = 0; font_paths[i]; i++)
    {
        if (FT_New_Face(library, font_paths[i], 0, &face) == 0)
        {
            printf("font loaded: %s\n", font_paths[i]);
            ok = true;
            break;
        }
    }
    if (!ok)
        return false;

    FT_Set_Pixel_Sizes(face, 0, 16);
    return true;
}

int g_char_step = 0;  // 每个字符占用的水平像素
int g_line_chars = 0; // 一行固定码点数

int utf8_count(const char *s)
{
    int n = 0, i = 0;
    while (s[i])
    {
        int adv;
        utf8_next(s + i, &adv);
        i += adv;
        n++;
    }
    return n;
}
// 等宽字体下每个字符宽度一致，直接取一个字符的 advance
int calc_mono_step(void)
{
    if (!face)
        return 9;
    if (FT_Load_Char(face, '0', FT_LOAD_DEFAULT) == 0)
        return face->glyph->advance.x >> 6;
    return 9;
}

// 从 UTF-8 字符串解出一个码点，返回码点，*adv 返回消耗的字节数
static uint32_t utf8_next(const char *s, int *adv)
{
    unsigned char c = (unsigned char)s[0];
    if (c < 0x80)
    {
        *adv = 1;
        return c;
    }
    if ((c & 0xE0) == 0xC0)
    {
        *adv = 2;
        return ((c & 0x1F) << 6) | ((unsigned char)s[1] & 0x3F);
    }
    if ((c & 0xF0) == 0xE0)
    {
        *adv = 3;
        return ((c & 0x0F) << 12) | (((unsigned char)s[1] & 0x3F) << 6) | ((unsigned char)s[2] & 0x3F);
    }
    *adv = 1;
    return '?';
}
void draw_text_to_buffer(uint32_t *bits, int stride, const char *text,
                         uint32_t text_color) // text_color 使用 Android 原生 0xAABBGGRR
{
    int pen_x = 5;
    int pen_y = 4;

    uint8_t text_a = (text_color >> 24) & 0xFF;
    uint8_t text_b = (text_color >> 16) & 0xFF;
    uint8_t text_g = (text_color >> 8) & 0xFF;
    uint8_t text_r = text_color & 0xFF;

    int i = 0;
    while (text[i] != '\0')
    {
        int adv;
        uint32_t cp = utf8_next(text + i, &adv);
        i += adv;

        if (FT_Load_Char(face, cp, FT_LOAD_RENDER))
            continue;

        FT_GlyphSlot slot = face->glyph;
        FT_Bitmap *bitmap = &slot->bitmap;

        int glyph_top = pen_y + 12 - slot->bitmap_top;
        // ↓↓↓ 新增：每个字形算一次居中偏移 ↓↓↓
        int adv_w = slot->advance.x >> 6;
        int center_off = (g_char_step - adv_w) / 2;
        // ↑↑↑ 新增结束 ↑↑↑
        for (int y = 0; y < bitmap->rows; y++)
        {
            int pixel_y = glyph_top + y;
            if (pixel_y < 0 || pixel_y >= height)
                continue;
            uint32_t *line = bits + pixel_y * stride;

            for (int x = 0; x < bitmap->width; x++)
            {
                // ↓↓↓ 改这一行：加上 center_off ↓↓↓
                int pixel_x = pen_x + center_off + slot->bitmap_left + x;
                // ↑↑↑ 改完 ↑↑↑
                // int pixel_x = pen_x + slot->bitmap_left + x;
                if (pixel_x < 0 || pixel_x >= width)
                    continue;

                uint8_t alpha = bitmap->buffer[y * bitmap->width + x];
                if (alpha == 0)
                    continue;

                if (alpha == 255)
                {
                    line[pixel_x] = text_color;
                }
                else
                {
                    uint32_t bg = line[pixel_x];
                    uint8_t bg_a = (bg >> 24) & 0xFF;
                    uint8_t bg_b = (bg >> 16) & 0xFF;
                    uint8_t bg_g = (bg >> 8) & 0xFF;
                    uint8_t bg_r = bg & 0xFF;

                    uint8_t out_r = (text_r * alpha + bg_r * (255 - alpha)) / 255;
                    uint8_t out_g = (text_g * alpha + bg_g * (255 - alpha)) / 255;
                    uint8_t out_b = (text_b * alpha + bg_b * (255 - alpha)) / 255;

                    line[pixel_x] = ((uint32_t)bg_a << 24) |
                                    ((uint32_t)out_b << 16) |
                                    ((uint32_t)out_g << 8) |
                                    out_r;
                }
            }
        }
        pen_x += g_char_step;
        // pen_x += (slot->advance.x >> 6);
    }
}

/*
// 绘制一整行文本到指定的 bits 中
void draw_text_to_bufferbak(uint32_t *bits, int stride, const char *text, uint32_t text_color)
{
    int pen_x = 5; // 靠左留出 5 像素边距
    int pen_y = 4; // 靠上留出几像素对齐

    // 拆解文字颜色的 RGBA 分量 (假设小端序 ABGR/RGBA 格式，我们根据实际情况拆分)
    // 这里以常规 RGBA 为例，提取出 R, G, B 分量
    uint8_t text_r = (text_color >> 24) & 0xFF;
    uint8_t text_g = (text_color >> 16) & 0xFF;
    uint8_t text_b = (text_color >> 8) & 0xFF;
    uint8_t text_a = text_color & 0xFF; // 通常为 0xFF 不透明

    for (int i = 0; text[i] != '\0'; i++)
    {
        if (FT_Load_Char(face, text[i], FT_LOAD_RENDER))
            continue;

        FT_GlyphSlot slot = face->glyph;
        FT_Bitmap *bitmap = &slot->bitmap;

        int glyph_top = pen_y + 12 - slot->bitmap_top;

        for (int y = 0; y < bitmap->rows; y++)
        {
            int pixel_y = glyph_top + y;
            if (pixel_y >= height || pixel_y < 0)
                continue;

            uint32_t *line = bits + (pixel_y * stride);

            for (int x = 0; x < bitmap->width; x++)
            {
                int pixel_x = pen_x + slot->bitmap_left + x;
                if (pixel_x >= width || pixel_x < 0)
                    continue;

                // 获取 FreeType 的抗锯齿灰度值 (0 - 255)
                uint8_t font_alpha = bitmap->buffer[y * bitmap->width + x];
                if (font_alpha == 0)
                    continue; // 完全透明的地方不用管

                if (font_alpha == 255)
                {
                    // 核心区域，直接覆盖为文字颜色
                    line[pixel_x] = text_color;
                }
                else
                {
                    // --- 核心修复：边缘过渡区域，进行 Alpha 混合 ---
                    uint32_t bg_pixel = line[pixel_x];

                    // 拆解当前位置原本的背景色
                    uint8_t bg_r = (bg_pixel >> 24) & 0xFF;
                    uint8_t bg_g = (bg_pixel >> 16) & 0xFF;
                    uint8_t bg_b = (bg_pixel >> 8) & 0xFF;
                    uint8_t bg_a = bg_pixel & 0xFF;

                    // 计算混合权重 (0.0 ~ 1.0 映射到 0 ~ 255)
                    // 使用整数运算加速：混合后颜色 = (文字 * alpha + 背景 * (255 - alpha)) / 255
                    uint8_t out_r = (text_r * font_alpha + bg_r * (255 - font_alpha)) / 255;
                    uint8_t out_g = (text_g * font_alpha + bg_g * (255 - font_alpha)) / 255;
                    uint8_t out_b = (text_b * font_alpha + bg_b * (255 - font_alpha)) / 255;

                    // 维持原背景的透明度或者设为不透明
                    uint8_t out_a = bg_a;

                    // 重新组合像素写入 Buffer (请根据你手机的真实通道顺序微调，这里对应 0xRRGGBBAA)
                    line[pixel_x] = (out_r << 24) | (out_g << 16) | (out_b << 8) | out_a;
                }
            }
        }
        pen_x += (slot->advance.x >> 6); // 画笔右移
    }
}
*/
void get_ram_busy(int *a, int *b)
{
    struct sysinfo si;
    unsigned long long total, avail;

    if (sysinfo(&si) != 0)
        return;
    total = (unsigned long long)si.totalram * si.mem_unit;
    avail = ((unsigned long long)si.freeram + si.bufferram) * si.mem_unit;
    if (total == 0 || avail > total)
        return;
    *b = total - avail;
    *a = (int)((total - avail) * 100 / total);
}
void fd_get_ram_busy(int fd, int *a, int *b)
{
    char *p = 0;
    int val = 0;
    int ret = pread(fd, buf, bufs, 0);
    if (ret > 0)
    {
        buf[ret] = '\0'; // 确保字符串结束
        p = strstr(buf, "MemTotal");
        if (p == 0)
            return;
        if (sscanf(p, "MemTotal:%d kB", &val) != 1)
            return;
        p = strstr(buf, "MemAvailable");
        if (p == 0)
            return;
        if (sscanf(p, "MemAvailable:%d kB", b) != 1)
            return;
        *a = (int)(((long long)(val - *b) * 100) / val);
    }
    return;
}
int get_cpu_busy1(FILE *fp)
{
    fseek(fp, 0, SEEK_SET);
    static unsigned long long prev_idle = 0, prev_total = 0;
    unsigned long long user, nice, system, idle, iowait, irq, softirq;
    unsigned long long total, idle_all, total_diff, idle_diff;
    if (!fp)
        return -1;
    if (fscanf(fp, "cpu %llu %llu %llu %llu %llu %llu %llu",
               &user, &nice, &system, &idle, &iowait, &irq, &softirq) != 7)
    {
        fclose(fp);
        return -1;
    }

    idle_all = idle + iowait;
    total = user + nice + system + idle_all + irq + softirq;

    if (prev_total == 0)
    { // 首次调用，没有基准，返回 0
        prev_idle = idle_all;
        prev_total = total;
        return 0;
    }

    total_diff = total - prev_total;
    idle_diff = idle_all - prev_idle;
    prev_idle = idle_all;
    prev_total = total;

    if (total_diff == 0)
        return 0;

    // 繁忙率 = (总时间增量 - 空闲时间增量) / 总时间增量
    return (int)((total_diff - idle_diff) * 100 / total_diff);
}
int get_cpu_busy(FILE *fp)
{
    fseek(fp, 0, SEEK_SET);
    static unsigned long long prev_idle = 0, prev_total = 0;
    unsigned long long user, nice, system, idle, iowait, irq, softirq;
    unsigned long long total, idle_all, total_diff, idle_diff;

    if (!fp)
        return -1;
    if (fscanf(fp, "cpu %llu %llu %llu %llu %llu %llu %llu",
               &user, &nice, &system, &idle, &iowait, &irq, &softirq) != 7)
    {
        fclose(fp);
        return -1;
    }

    // 关键：将 iowait 与 idle 合并计算“非繁忙”时间
    idle_all = idle + iowait;
    total = user + nice + system + idle_all + irq + softirq;

    if (prev_total == 0)
    {
        prev_idle = idle_all;
        prev_total = total;
        return 0;
    }

    total_diff = total - prev_total;
    idle_diff = idle_all - prev_idle;
    prev_idle = idle_all;
    prev_total = total;

    if (total_diff == 0)
        return 0;

    // 繁忙率 = (总增量 - 非繁忙增量) / 总增量
    return (int)((total_diff - idle_diff) * 100 / total_diff);
}
float get_val(int fd, off_t offset)
{

    float val = 0;
    int ret = pread(fd, buf, bufs, offset);
    if (ret > 0)
    {
        buf[ret] = '\0'; // 确保字符串结束
        sscanf(buf, "%f", &val);
    }
    return val;
}
// 返回一段文本在已初始化字体下的像素宽度（不含任何边距）
// 必须在 init_font() 成功之后调用
int measure_text_width(const char *text)
{
    if (face == NULL || text == NULL)
        return 0;

    int total = 0, i = 0;
    while (text[i] != '\0')
    {
        int adv;
        uint32_t cp = utf8_next(text + i, &adv);
        i += adv;
        if (FT_Load_Char(face, cp, FT_LOAD_DEFAULT) == 0)
            total += face->glyph->advance.x >> 6;
    }
    return total;
}

// 返回包含左右边距的 surface 宽度
// left_pad 要和 draw_text_to_buffer 里的 pen_x 初值一致
int calc_surface_width(const char *text, int left_pad, int right_pad)
{
    return measure_text_width(text) + left_pad + right_pad;
}
int running = 1;
void signal_handler(int sig)
{
    printf("\n收到信号 %d，正在退出...\n", sig);
    running = 0;
}
int main(int argc, char **argv)
{
    char status_text[1024];
    buf = status_text;
    bufs = 1024;
    int xx = 0;
    int yy = 0;
    if (argc >= 3)
    {
        xx = atoi(argv[1]);
        yy = atoi(argv[2]);
    }
    signal(SIGINT, signal_handler);
    printf("--- Native Status Monitor Start pid: %d ---\n", getpid());
    if (!init_font())
    {
        fprintf(stderr, "错误: 无法初始化 FreeType 字体\n");
        return 1;
    }
    const char *f = "fps:%-5.1f CPU:%3d%% %3d°C GPU:%3d%% %3d°C %4dMhz RAM:%3d%% %5dM  BAT:%4dmA";

    // 检测是否真等宽
    g_char_step = calc_mono_step();
    {
        int adv_w = 0;
        if (FT_Load_Char(face, 'W', FT_LOAD_DEFAULT) == 0)
            adv_w = face->glyph->advance.x >> 6;
        if (adv_w != g_char_step)
            printf("警告：当前字体非严格等宽('0'=%d, 'W'=%d)，靠固定步进对齐\n",
                   g_char_step, adv_w);
    }
    snprintf(status_text, sizeof(status_text),
             f,
             999.9,              // fps 最大
             100, 100, 100, 100, // CPU/GPU 占用与温度
             999,                // GPU 频率最大
             99999, 100,         // RAM 最大
             9999);              // 电池电流最大

    g_line_chars = utf8_count(buf);     // 码点数，不是字节数
    width = g_char_step * g_line_chars; // 左右各 5px
    if (width < 100)
        width = 100;
    if (width > 2000)
        width = 2000;

    printf("char_step=%d line_chars=%d width=%d\n",
           g_char_step, g_line_chars, width);

    /*int char_step = calc_mono_step();
    // 一行固定字符数
    int STATUS_CHARS = strlen(buf);
    width = char_step * STATUS_CHARS + 10; // 左右各 5px 边距
    printf("char_step=%d width=%d\n", char_step, width);
    */
    // 1. 解析符号（GetComposerInstance 内部已自动调用 Resolve，可省略）
    android::ANativeWindowCreator::SetupCustomApiResolver({});

    // 2. 用统一接口创建 surface
    android::ANativeWindowCreator::CreateOptions opts{
        .name = "StatusOverlay",
        .width = (int32_t)width,
        .height = (int32_t)height,
        .skipScreenshot = false,
    };
    ANativeWindow *window = android::ANativeWindowCreator::Create(opts);
    if (window == nullptr)
    {
        fprintf(stderr, "ANativeWindowCreator::Create 失败\n");
        return 1;
    }
    ANativeWindow_Buffer buffer;

    /*
    OnePlus6T:/ # cat  /sys/class/kgsl/kgsl-3d0/gpu_busy_percentage
0 %
OnePlus6T:/ # cat  /sys/class/kgsl/kgsl-3d0/gpuclk
710000000
OnePlus6T:/ # cat  /sys/class/kgsl/kgsl-3d0/clock_mhz
710
OnePlus6T:/ # cat  /sys/class/kgsl/kgsl-3d0/gpuclk
710000000
OnePlus6T:/ #
OnePlus6T:/ # cat  /sys/class/power_supply/battery/current_now
-317000
OnePlus6T:/ #
# CPU 小核（取一个代表）
cat /sys/class/thermal/thermal_zone1/temp

# CPU 大核
cat /sys/class/thermal/thermal_zone7/temp

# GPU
cat /sys/class/thermal/thermal_zone11/temp
*/
    int fd_gpu_busy = open("/sys/class/kgsl/kgsl-3d0/gpu_busy_percentage", 0);
    int fd_gpu_mhz = open("/sys/class/kgsl/kgsl-3d0/clock_mhz", 0);
    int fd_battery_now = open("/sys/class/power_supply/battery/current_now", 0);
    int fd_cpu_temp = open("/sys/class/thermal/thermal_zone7/temp", 0);
    int fd_gpu_temp = open("/sys/class/kgsl/kgsl-3d0/temp", 0);
    int fd_fps = open("/sys/kernel/debug/dri/0/crtc112/fps", 0);
    int fd_mem = open("/proc/meminfo", 0);
    FILE *fp_stat = fopen("/proc/stat", "r");

    float gpu_busy = 0;
    float gpu_mhz = 0;
    float battery_now = 0;
    int cpu_busy = 0;
    int ram_busy = 0;
    int memfree = 0;
    float cpu_temp = 0;
    float gpu_temp = 0;
    float fps = 0;

    while (running)
    {
        if (ANativeWindow_lock(window, &buffer, nullptr) == 0)
        {
            uint32_t *bits = (uint32_t *)buffer.bits;

            // 1. 清屏：这里用半透明黑色背景 (0x80000000) 或者全透明 (0x00000000)
            // 这样你的状态栏文字就能完美悬浮在系统画面之上了
            uint32_t bg_color = 0xff000000; // 带一点黑色半透明遮罩
            for (int y = 0; y < buffer.height; y++)
            {
                uint32_t *line = bits + (y * buffer.stride);
                for (int x = 0; x < buffer.width; x++)
                {
                    line[x] = bg_color;
                }
            }
            if (fd_gpu_busy > 0)
            {
                gpu_busy = get_val(fd_gpu_busy, 0);
            }
            if (fd_gpu_mhz > 0)
            {
                gpu_mhz = get_val(fd_gpu_mhz, 0);
            }
            if (fd_battery_now > 0)
            {
                battery_now = -get_val(fd_battery_now, 0);
            }
            if (fp_stat != NULL)
            {
                cpu_busy = get_cpu_busy(fp_stat);
            }
            if (fd_gpu_temp > 0)
                gpu_temp = get_val(fd_gpu_temp, 0);
            if (fd_cpu_temp > 0)
                cpu_temp = get_val(fd_cpu_temp, 0);
            if (fd_fps > 0)
                fps = get_val(fd_fps, 5);
            if (fd_mem > 0)
            {
                fd_get_ram_busy(fd_mem, &ram_busy, &memfree);
            }
            else
                get_ram_busy(&ram_busy, &memfree);
            // 2. 模拟/获取 CPU 和 内存数据
            snprintf(status_text, sizeof(status_text), f, fps, cpu_busy, (int)cpu_temp / 1000, (int)gpu_busy, (int)gpu_temp / 1000, (int)gpu_mhz, ram_busy, -memfree / 1024, (int)battery_now / 1000);
            // 3. 绘制文字 (绿色: 0xFF00FF00)
            /*draw_text_to_buffer(bits, buffer.stride, status_text, COLOR_WHITE);*/
            int cur_cps = utf8_count(status_text);
            if (cur_cps < g_line_chars)
            {
                size_t byte_len = strlen(status_text);
                size_t pad = g_line_chars - cur_cps;
                if (byte_len + pad < sizeof(status_text))
                {
                    memset(status_text + byte_len, ' ', pad);
                    status_text[byte_len + pad] = '\0';
                }
            }

            draw_text_to_buffer(bits, buffer.stride, status_text, COLOR_WHITE);
            ANativeWindow_unlockAndPost(window);
        }
        sleep(1); // 每秒刷新一次
    }
    android::ANativeWindowCreator::Destroy(window);
    FT_Done_Face(face);
    FT_Done_FreeType(library);
    if (fd_gpu_busy > 0)
        close(fd_gpu_busy);
    if (fd_gpu_mhz > 0)
        close(fd_gpu_mhz);
    if (fd_battery_now > 0)
        close(fd_battery_now);
    if (fd_cpu_temp > 0)
        close(fd_cpu_temp);
    if (fd_gpu_temp > 0)
        close(fd_gpu_temp);
    if (fd_fps > 0)
        close(fd_fps);
    if (fp_stat != NULL)
        fclose(fp_stat);
    return 0;
}
