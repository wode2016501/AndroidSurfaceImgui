/*
你现在走的是 ImageReader 路线：

1. AImageReader_newWithUsage 创建一个 ImageReader，拿到它的 ANativeWindow（gReaderWindow）。
2. AMediaCodec_configure(videoCodec, fmt, gReaderWindow, ...) 让解码器直接往这个 Surface 上输出。
3. 解码出的帧通过 releaseOutputBuffer(outIdx, true) 送到 ImageReader，AImageReader_acquireLatestImage 拿到 AImage。
4. AImage_getHardwareBuffer 拿到 AHardwareBuffer，再 eglGetNativeClientBufferANDROID + eglCreateImage 转成 EGLImage。
5. 把 EGLImage 绑到 GL_TEXTURE_EXTERNAL_OES 上，用你的 OES 着色器画到 gVideoTextureId（FBO），最后 ImGui Image 显示这个 2D 纹理。

问题就出在第 2~3 步：MTK 的 OMX 解码器在 Android 8 上无法从 ImageReader 的 Surface 分配到满足要求的图形缓冲区，start 就失败。
如果你指的是音乐/视频播放器里的按钮，通常就是：⏸ 暂停、⏹ 停止。

                如果你指的是音乐/视频播放器里的按钮，通常就是：⏸ 暂停、⏹ 停止。
                播放符号/字符：

· ▶ 播放（实心三角）
· ▷ 播放（空心三角）
· ⏵ 播放按钮
· ⏯ 播放/暂停切换
· ⏩ 快进
· ⏪ 快退

可直接复制：
▶ ⏵ ⏯

播放器常用组合：
⏮ ⏪ ⏯ ⏩ ⏭

*/
#include "Global.h"
#include "AImGui.h"

#include <jni.h>
#include <thread>
#include <mutex>
#include <chrono>
#include <atomic>
#include <deque>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <algorithm>

#include <stdio.h>
#include <unistd.h>
#include <sys/time.h>
#include <fcntl.h>
#include <pthread.h>

// ---------- 视频解码 ----------
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <media/NdkMediaExtractor.h>
#include <media/NdkImageReader.h>
#include <media/NdkImage.h>
#include <android/hardware_buffer.h>

// ---------- OpenGL / EGL ----------
#define EGL_EGLEXT_PROTOTYPES
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES3/gl3ext.h>

// ---------- OpenSL ES ----------
#include <SLES/OpenSLES.h>
#include <SLES/OpenSLES_Android.h>

#ifndef GL_TEXTURE_BINDING_EXTERNAL_OES
#define GL_TEXTURE_BINDING_EXTERNAL_OES 0x8D67
#endif
#ifndef GL_TEXTURE_EXTERNAL_OES
#define GL_TEXTURE_EXTERNAL_OES 0x8D65
#endif
#ifndef EGL_NATIVE_BUFFER_ANDROID
#define EGL_NATIVE_BUFFER_ANDROID 0x3140
#endif

// ============================================================
// 全局状态
// ============================================================
static int video_width = 1280;
static int video_height = 720;
int pthcount = 0;
static std::atomic<bool> gIsPlaying{true};
static std::atomic<bool> gPaused{false};
static std::atomic<int64_t> gSeekVideoUs{-1};
static std::atomic<int64_t> gSeekAudioUs{-1};
static std::atomic<int64_t> gDurationUs{0};
static std::atomic<int64_t> gCurrentPosUs{0};

static AMediaCodec *videoCodec = nullptr;
static AMediaCodec *audioCodec = nullptr;
static AImageReader *gImageReader = nullptr;
static ANativeWindow *gReaderWindow = nullptr;

static GLuint gOesTextureId = 0;
static GLuint gVideoTextureId = 0;
static GLuint gBlitFboId = 0;
static GLuint gOesShaderProg = 0;
static GLuint gQuadVao = 0;
static GLuint gQuadVbo = 0;

static bool gTexturesInited = false;
static bool gPlayerInited = false;

static pthread_t gAudioThread, gVideoThread;
static bool gAudioThreadRunning = false;
static bool gVideoThreadRunning = false;
static int gVideoFd = -1;
const char *videoPath = nullptr;
// ============================================================
// 字幕/歌词
// ============================================================
struct SubtitleLine
{
    int64_t startUs;
    int64_t endUs; // LRC 没有结束时间，用下一条的 start 或 start+5s
    std::string text;
};

static std::vector<SubtitleLine> gSubtitles;
static std::mutex gSubMutex;
static bool gSubtitleEnabled = true;
// ============================================================
// 着色器（Y 翻转只在这里做一次）
// ============================================================
static const char *OES_VERTEX_SHADER = R"glsl(
#version 300 es
layout (location = 0) in vec2 aPos;
layout (location = 1) in vec2 aTexCoords;
out vec2 TexCoords;
void main() {
    TexCoords = vec2(aTexCoords.x, 1.0 - aTexCoords.y);
    gl_Position = vec4(aPos.x, aPos.y, 0.0, 1.0);
}
)glsl";

static const char *OES_FRAGMENT_SHADER = R"glsl(
#version 300 es
#extension GL_OES_EGL_image_external_essl3 : require
precision mediump float;
out vec4 FragColor;
in  vec2 TexCoords;
uniform samplerExternalOES uOesTexture;
void main() { FragColor = texture(uOesTexture, TexCoords); }
)glsl";

// ============================================================
// 工具
// ============================================================
static int64_t getNowUs()
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (int64_t)tv.tv_sec * 1000000ll + tv.tv_usec;
}

static EGLDisplay currentEglDisplay()
{
    EGLDisplay d = eglGetCurrentDisplay();
    if (d == EGL_NO_DISPLAY)
        d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    return d;
}

// ============================================================
// OpenSL ES 音频输出
// ============================================================
static SLObjectItf g_slEngineObj = nullptr;
static SLEngineItf g_slEngine = nullptr;
static SLObjectItf g_slOutputMixObj = nullptr;
static SLObjectItf g_slPlayerObj = nullptr;
static SLPlayItf g_slPlay = nullptr;
static SLAndroidSimpleBufferQueueItf g_slQueue = nullptr;

static std::deque<uint8_t *> g_slBuffers;
static std::mutex g_slMutex;
static std::condition_variable g_slCond;
static const size_t SL_MAX_PENDING = 4;
static bool g_slInited = false;

static void sl_buffer_queue_callback(SLAndroidSimpleBufferQueueItf /*bq*/, void * /*ctx*/)
{
    std::lock_guard<std::mutex> lk(g_slMutex);
    if (!g_slBuffers.empty())
    {
        delete[] g_slBuffers.front();
        g_slBuffers.pop_front();
    }
    g_slCond.notify_one();
}

static void DestroyOpenSL()
{
    if (g_slPlayerObj)
    {
        if (g_slPlay)
            (*g_slPlay)->SetPlayState(g_slPlay, SL_PLAYSTATE_STOPPED);
        if (g_slQueue)
            (*g_slQueue)->Clear(g_slQueue);
        (*g_slPlayerObj)->Destroy(g_slPlayerObj);
        g_slPlayerObj = nullptr;
        g_slPlay = nullptr;
        g_slQueue = nullptr;
    }
    if (g_slOutputMixObj)
    {
        (*g_slOutputMixObj)->Destroy(g_slOutputMixObj);
        g_slOutputMixObj = nullptr;
    }
    if (g_slEngineObj)
    {
        (*g_slEngineObj)->Destroy(g_slEngineObj);
        g_slEngineObj = nullptr;
        g_slEngine = nullptr;
    }
    {
        std::lock_guard<std::mutex> lk(g_slMutex);
        for (auto p : g_slBuffers)
            delete[] p;
        g_slBuffers.clear();
    }
    g_slCond.notify_all();
    g_slInited = false;
}

static bool InitOpenSL(int sampleRate, int channels)
{
    if (g_slInited)
        return true;

    if (slCreateEngine(&g_slEngineObj, 0, nullptr, 0, nullptr, nullptr) != SL_RESULT_SUCCESS)
    {
        fprintf(stderr, "[-] slCreateEngine 失败\n");
        return false;
    }
    if ((*g_slEngineObj)->Realize(g_slEngineObj, SL_BOOLEAN_FALSE) != SL_RESULT_SUCCESS)
    {
        fprintf(stderr, "[-] engine Realize 失败\n");
        goto fail;
    }
    if ((*g_slEngineObj)->GetInterface(g_slEngineObj, SL_IID_ENGINE, &g_slEngine) != SL_RESULT_SUCCESS)
    {
        fprintf(stderr, "[-] GetInterface ENGINE 失败\n");
        goto fail;
    }
    if ((*g_slEngine)->CreateOutputMix(g_slEngine, &g_slOutputMixObj, 0, nullptr, nullptr) != SL_RESULT_SUCCESS)
    {
        fprintf(stderr, "[-] CreateOutputMix 失败\n");
        goto fail;
    }
    if ((*g_slOutputMixObj)->Realize(g_slOutputMixObj, SL_BOOLEAN_FALSE) != SL_RESULT_SUCCESS)
    {
        fprintf(stderr, "[-] outputMix Realize 失败\n");
        goto fail;
    }

    {
        SLDataLocator_AndroidSimpleBufferQueue locBufQ = {
            SL_DATALOCATOR_ANDROIDSIMPLEBUFFERQUEUE,
            (SLuint32)SL_MAX_PENDING};

        SLuint32 channelMask = (channels == 1)
                                   ? SL_SPEAKER_FRONT_CENTER
                                   : (SL_SPEAKER_FRONT_LEFT | SL_SPEAKER_FRONT_RIGHT);

        SLDataFormat_PCM pcmFmt = {
            SL_DATAFORMAT_PCM,
            (SLuint32)channels,
            (SLuint32)(sampleRate * 1000),
            SL_PCMSAMPLEFORMAT_FIXED_16,
            SL_PCMSAMPLEFORMAT_FIXED_16,
            channelMask,
            SL_BYTEORDER_LITTLEENDIAN};

        SLDataSource src = {&locBufQ, &pcmFmt};

        SLDataLocator_OutputMix locOut = {SL_DATALOCATOR_OUTPUTMIX, g_slOutputMixObj};
        SLDataSink snk = {&locOut, nullptr};

        const SLInterfaceID ids[1] = {SL_IID_ANDROIDSIMPLEBUFFERQUEUE};
        const SLboolean req[1] = {SL_BOOLEAN_TRUE};

        if ((*g_slEngine)->CreateAudioPlayer(g_slEngine, &g_slPlayerObj, &src, &snk, 1, ids, req) != SL_RESULT_SUCCESS)
        {
            fprintf(stderr, "[-] CreateAudioPlayer 失败\n");
            goto fail;
        }
        if ((*g_slPlayerObj)->Realize(g_slPlayerObj, SL_BOOLEAN_FALSE) != SL_RESULT_SUCCESS)
        {
            fprintf(stderr, "[-] player Realize 失败\n");
            goto fail;
        }
        if ((*g_slPlayerObj)->GetInterface(g_slPlayerObj, SL_IID_PLAY, &g_slPlay) != SL_RESULT_SUCCESS)
        {
            fprintf(stderr, "[-] GetInterface PLAY 失败\n");
            goto fail;
        }
        if ((*g_slPlayerObj)->GetInterface(g_slPlayerObj, SL_IID_ANDROIDSIMPLEBUFFERQUEUE, &g_slQueue) != SL_RESULT_SUCCESS)
        {
            fprintf(stderr, "[-] GetInterface BUFQUEUE 失败\n");
            goto fail;
        }
        if ((*g_slQueue)->RegisterCallback(g_slQueue, sl_buffer_queue_callback, nullptr) != SL_RESULT_SUCCESS)
        {
            fprintf(stderr, "[-] RegisterCallback 失败\n");
            goto fail;
        }
        if ((*g_slPlay)->SetPlayState(g_slPlay, SL_PLAYSTATE_PLAYING) != SL_RESULT_SUCCESS)
        {
            fprintf(stderr, "[-] SetPlayState 失败\n");
            goto fail;
        }
    }

    g_slInited = true;
    fprintf(stderr, "[OpenSL] 初始化成功: %d Hz, %d ch\n", sampleRate, channels);
    return true;

fail:
    DestroyOpenSL();
    return false;
}

// ============================================================
// 音频线程
// ============================================================
struct AudioThreadArgs
{
    int fd;
    off_t fileSize;
};

static void *audio_thread_func(void *arg)
{
    // fprintf(stderr, "[音频线程] 启动...\n");
    AudioThreadArgs *args = (AudioThreadArgs *)arg;

    // int extractorFd = dup(args->fd);
    int extractorFd = open(videoPath, O_RDONLY);
    AMediaExtractor *audioExtractor = AMediaExtractor_new();
    AMediaExtractor_setDataSourceFd(audioExtractor, extractorFd, 0, args->fileSize);

    int audioTrackIdx = -1;
    int numTracks = AMediaExtractor_getTrackCount(audioExtractor);
    for (int i = 0; i < numTracks; i++)
    {
        AMediaFormat *fmt = AMediaExtractor_getTrackFormat(audioExtractor, i);
        const char *mime = nullptr;
        AMediaFormat_getString(fmt, AMEDIAFORMAT_KEY_MIME, &mime);
        if (mime && strncmp(mime, "audio/", 6) == 0)
        {
            // printf("[音频] 发现音频轨道: %s\n", mime);
            audioTrackIdx = i;
            AMediaExtractor_selectTrack(audioExtractor, i);
            AMediaFormat_delete(fmt);
            break;
        }
        AMediaFormat_delete(fmt);
    }
    // printf("[音频] 轨道数: %d, 选中音频轨道: %d\n", numTracks, audioTrackIdx);

    if (audioTrackIdx == -1)
    {
        fprintf(stderr, "[-] 未找到音频轨道\n");
        AMediaExtractor_delete(audioExtractor);
        close(extractorFd);
        delete args;
        pthcount--;
        return nullptr;
    }

    AMediaCodecBufferInfo aInfo;
    bool audioInputEOS = false;
    bool audioOutputEOS = false;
    bool slReady = false;
    bool inEOS = true;
    while (gIsPlaying && !audioOutputEOS)
    {
        // ★ 暂停
        if (gPaused)
        {
            usleep(10 * 1000);
            continue;
        }

        // ★ Seek
        int64_t seekTo = gSeekAudioUs.exchange(-1);
        if (seekTo >= 0)
        {
            // printf( "[音频] 快进 -> %.3f s\n", seekTo / 1e6);
            AMediaCodec_flush(audioCodec);
            AMediaExtractor_seekTo(audioExtractor, seekTo, AMEDIAEXTRACTOR_SEEK_CLOSEST_SYNC);
            audioInputEOS = false;
            audioOutputEOS = false;
            if (g_slQueue)
                (*g_slQueue)->Clear(g_slQueue);
            {
                std::lock_guard<std::mutex> lk(g_slMutex);
                for (auto p : g_slBuffers)
                    delete[] p;
                g_slBuffers.clear();
            }
            g_slCond.notify_all();
        }

        // ---------- 喂输入 ----------
        if (!audioInputEOS && inEOS)
        {
            // printf("[音频输入] activeTrack=%d, audioTrackIdx=%d\n", AMediaExtractor_getSampleTrackIndex(audioExtractor), audioTrackIdx);

            /*int activeTrack = AMediaExtractor_getSampleTrackIndex(audioExtractor);
            if (activeTrack == -1)
                fprintf(stderr, "[音频输入] activeTrack=%d, audioTrackIdx=%d\n", activeTrack, audioTrackIdx);

            if (activeTrack == audioTrackIdx)
            {*/
            ssize_t inIdx = AMediaCodec_dequeueInputBuffer(audioCodec, 1000);
            if (inIdx >= 0)
            {
                size_t bufSize = 0;
                uint8_t *buf = AMediaCodec_getInputBuffer(audioCodec, inIdx, &bufSize);
                ssize_t sampleSize = AMediaExtractor_readSampleData(audioExtractor, buf, bufSize);
                if (sampleSize < 0)
                {
                    AMediaCodec_queueInputBuffer(audioCodec, inIdx, 0, 0, 0,
                                                 AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
                    fprintf(stderr, "[音频输入] 结束%ld\n", (long)sampleSize);
                    // audioInputEOS = true;
                    inEOS = false;
                }
                else
                {
                    int64_t pts = AMediaExtractor_getSampleTime(audioExtractor);
                    AMediaCodec_queueInputBuffer(audioCodec, inIdx, 0, sampleSize, pts, 0);
                    AMediaExtractor_advance(audioExtractor);
                }
            }
            //}
            /*else if (activeTrack == -1)
            {
                ssize_t inIdx = AMediaCodec_dequeueInputBuffer(audioCodec, 1000);
                if (inIdx >= 0)
                    AMediaCodec_queueInputBuffer(audioCodec, inIdx, 0, 0, 0,
                                                 AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
                audioInputEOS = true;
                fprintf(stderr, "[音频] 输入:(activeTrack == -1)\n\n");
            }*/
        }

        // ---------- 取输出 ----------
        ssize_t outAIdx = AMediaCodec_dequeueOutputBuffer(audioCodec, &aInfo, 1000);
        if (outAIdx >= 0)
        {
            // printf("[音频] 输出: size=%d, offset=%d, pts=%.3f s, flags=%u\n",       (int)aInfo.size, (int)aInfo.offset, aInfo.presentationTimeUs / 1e6,             (unsigned)aInfo.flags);
            if (aInfo.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM)
            {
                fprintf(stderr, "[音频输出] 结束\n");
                audioOutputEOS = true;
            }
            gCurrentPosUs = aInfo.presentationTimeUs; // ★ 更新播放位置

            if (!slReady)
            {
                int32_t actualSampleRate = 44100;
                int32_t actualChannelCount = 2;
                int32_t pcmEncoding = 2;

                AMediaFormat *outFmt = AMediaCodec_getOutputFormat(audioCodec);
                if (outFmt)
                {
                    AMediaFormat_getInt32(outFmt, AMEDIAFORMAT_KEY_SAMPLE_RATE, &actualSampleRate);
                    AMediaFormat_getInt32(outFmt, AMEDIAFORMAT_KEY_CHANNEL_COUNT, &actualChannelCount);
                    // AMediaFormat_getInt32(outFmt, AMEDIAFORMAT_KEY_PCM_ENCODING, &pcmEncoding);
                    AMediaFormat_delete(outFmt);
                }

                fprintf(stderr, "[音频] codec 真实输出: %d Hz, %d ch, PCM encoding=%d\n",
                        actualSampleRate, actualChannelCount, pcmEncoding);

                if (actualChannelCount < 1 || actualChannelCount > 2)
                {
                    fprintf(stderr, "[音频] 声道数 %d 不支持，降级 stereo\n", actualChannelCount);
                    actualChannelCount = 2;
                }
                if (pcmEncoding != 2)
                {
                    fprintf(stderr, "[音频] PCM encoding=%d 不是 16bit，OpenSL 输出可能异常\n", pcmEncoding);
                }

                if (!InitOpenSL(actualSampleRate, actualChannelCount))
                    fprintf(stderr, "[-] OpenSL 初始化失败，本次将静音播放\n");
                slReady = true;
            }

            if (aInfo.size > 0 && g_slInited && g_slQueue)
            {
                size_t outBufSize = 0;
                uint8_t *pcmBuf = AMediaCodec_getOutputBuffer(audioCodec, outAIdx, &outBufSize);
                if (pcmBuf != nullptr)
                {
                    bool ok = false;
                    {
                        std::unique_lock<std::mutex> lk(g_slMutex);
                        g_slCond.wait_for(lk, std::chrono::milliseconds(200),
                                          []
                                          { return g_slBuffers.size() < SL_MAX_PENDING ||
                                                   !gIsPlaying.load(); });
                        ok = gIsPlaying.load();
                    }

                    if (ok)
                    {
                        size_t sz = (size_t)aInfo.size;
                        uint8_t *copy = new uint8_t[sz];
                        memcpy(copy, pcmBuf + aInfo.offset, sz);

                        SLresult r = (*g_slQueue)->Enqueue(g_slQueue, copy, (SLuint32)sz);
                        if (r != SL_RESULT_SUCCESS)
                        {
                            delete[] copy;
                            fprintf(stderr, "[-] SL Enqueue 失败: %u\n", (unsigned)r);
                        }
                        else
                        {
                            std::lock_guard<std::mutex> lk(g_slMutex);
                            g_slBuffers.push_back(copy);
                        }
                    }
                }
            }
            AMediaCodec_releaseOutputBuffer(audioCodec, outAIdx, false);
        }
    }

    AMediaExtractor_delete(audioExtractor);
    close(extractorFd);
    delete args;
    fprintf(stderr, "[音频线程] 安全退出。\n");
    pthcount--;
    return nullptr;
}

// ============================================================
// 视频线程
// ============================================================
static void *video_decode_thread_func(void *arg)
{
    //  fprintf(stderr, "[视频解码线程] 启动...\n");
    if (videoCodec == nullptr)
    {
        fprintf(stderr, "[-] videoCodec is nullptr\n");
        pthcount--;
        return nullptr;
    }
    // int srcFd = *(int *)arg;
    /* int fd = dup(srcFd);
     off_t fileSize = lseek(fd, 0, SEEK_END);
     lseek(fd, 0, SEEK_SET);*/
    off_t fileSize = lseek(gVideoFd, 0, SEEK_END);
    lseek(gVideoFd, 0, SEEK_SET);

    AMediaExtractor *videoExtractor = AMediaExtractor_new();
    AMediaExtractor_setDataSourceFd(videoExtractor, gVideoFd, 0, fileSize);

    int videoTrackIdx = -1;
    int numTracks = AMediaExtractor_getTrackCount(videoExtractor);
    for (int i = 0; i < numTracks; i++)
    {
        AMediaFormat *fmt = AMediaExtractor_getTrackFormat(videoExtractor, i);
        const char *mime = nullptr;
        AMediaFormat_getString(fmt, AMEDIAFORMAT_KEY_MIME, &mime);
        if (mime && strncmp(mime, "video/", 6) == 0)
        {
            // printf("[视频] 发现视频轨道: %s\n", mime);
            videoTrackIdx = i;
            AMediaExtractor_selectTrack(videoExtractor, i);
            AMediaFormat_delete(fmt);
            break;
        }
        AMediaFormat_delete(fmt);
    }
    if (videoTrackIdx == -1)
    {
        fprintf(stderr, "[-] 未找到视频轨道\n");
        AMediaExtractor_delete(videoExtractor);
        close(gVideoFd);
        pthcount--;
        return nullptr;
    }
    AMediaCodecBufferInfo vInfo;
    bool videoInputEOS = false;
    bool videoOutputEOS = false;
    int64_t startTimeUs = getNowUs();
    bool inEOS = true;
    while (gIsPlaying && !videoOutputEOS)
    {

        // ★ 暂停
        if (gPaused)
        {
            usleep(10 * 1000);
            continue;
        }

        // ★ Seek
        int64_t seekTo = gSeekVideoUs.exchange(-1);
        if (seekTo >= 0)
        {
            //  fprintf(stderr, "[视频] seek -> %.3f s", seekTo / 1e6);
            AMediaCodec_flush(videoCodec);
            AMediaExtractor_seekTo(videoExtractor, seekTo, AMEDIAEXTRACTOR_SEEK_CLOSEST_SYNC);
            videoInputEOS = false;
            videoOutputEOS = false;
            startTimeUs = getNowUs() - seekTo;
            gCurrentPosUs = seekTo;
        }

        // ---------- 喂输入 ----------
        if (!videoInputEOS && inEOS)
        {
            /*int activeTrack = AMediaExtractor_getSampleTrackIndex(videoExtractor);
            if (activeTrack == -1)
                fprintf(stderr, "[视频输入] activeTrack=-1, videoTrackIdx=%d\n", videoTrackIdx);
            if (activeTrack == videoTrackIdx)
            {*/
            ssize_t inIdx = AMediaCodec_dequeueInputBuffer(videoCodec, 10000);
            if (inIdx >= 0)
            {
                // printf("[视频输入] \n");
                size_t bufSize = 0;
                uint8_t *buf = AMediaCodec_getInputBuffer(videoCodec, inIdx, &bufSize);
                ssize_t sampleSize = AMediaExtractor_readSampleData(videoExtractor, buf, bufSize);
                if (sampleSize < 0)
                {
                    AMediaCodec_queueInputBuffer(videoCodec, inIdx, 0, 0, 0,
                                                 AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
                    // videoInputEOS = true;
                    fprintf(stderr, "[视频输入] 结束%ld\n", (long)sampleSize);
                    inEOS = false;
                }
                else
                {
                    int64_t pts = AMediaExtractor_getSampleTime(videoExtractor);
                    AMediaCodec_queueInputBuffer(videoCodec, inIdx, 0, sampleSize, pts, 0);
                    AMediaExtractor_advance(videoExtractor);
                }
            }
            // }
            /*else if (activeTrack == -1)
            {
                ssize_t inIdx = AMediaCodec_dequeueInputBuffer(videoCodec, 1000);
                if (inIdx >= 0)
                    AMediaCodec_queueInputBuffer(videoCodec, inIdx, 0, 0, 0,
                                                 AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
                videoInputEOS = true;
            }*/
        }

        // ---------- 取输出 ----------
        ssize_t outVIdx = AMediaCodec_dequeueOutputBuffer(videoCodec, &vInfo, 1000);
        if (outVIdx >= 0)
        {
            if (vInfo.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM)
            {
                fprintf(stderr, "[视频输出] 结束\n");
                videoOutputEOS = true;
            }

            gCurrentPosUs = vInfo.presentationTimeUs; // ★ 更新播放位置

            int64_t elapsed = getNowUs() - startTimeUs;
            int64_t sleepUs = vInfo.presentationTimeUs - elapsed;
            if (sleepUs > 0 && !gPaused.load())
                usleep((useconds_t)sleepUs);

            AMediaCodec_releaseOutputBuffer(videoCodec, outVIdx, true);
        }
    }

    AMediaExtractor_delete(videoExtractor);
    close(gVideoFd);
    fprintf(stderr, "[视频解码线程] 安全退出。");
    pthcount--;
    return nullptr;
}

// ============================================================
// GL 资源初始化
// ============================================================
static void initVideoTextures()
{
    glGenTextures(1, &gOesTextureId);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, gOesTextureId);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);

    glGenTextures(1, &gVideoTextureId);
    glBindTexture(GL_TEXTURE_2D, gVideoTextureId);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, video_width, video_height,
                 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    glGenFramebuffers(1, &gBlitFboId);
    glBindFramebuffer(GL_FRAMEBUFFER, gBlitFboId);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                           GL_TEXTURE_2D, gVideoTextureId, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        fprintf(stderr, "[-] FBO INCOMPLETE\n");
    glBindFramebuffer(GL_FRAMEBUFFER, 0);

    GLuint vs = glCreateShader(GL_VERTEX_SHADER);
    glShaderSource(vs, 1, &OES_VERTEX_SHADER, NULL);
    glCompileShader(vs);
    GLuint fs = glCreateShader(GL_FRAGMENT_SHADER);
    glShaderSource(fs, 1, &OES_FRAGMENT_SHADER, NULL);
    glCompileShader(fs);
    gOesShaderProg = glCreateProgram();
    glAttachShader(gOesShaderProg, vs);
    glAttachShader(gOesShaderProg, fs);
    glLinkProgram(gOesShaderProg);
    glDeleteShader(vs);
    glDeleteShader(fs);

    float quadVertices[] = {
        -1,
        1,
        0,
        0,
        -1,
        -1,
        0,
        1,
        1,
        -1,
        1,
        1,
        -1,
        1,
        0,
        0,
        1,
        -1,
        1,
        1,
        1,
        1,
        1,
        0,
    };
    glGenVertexArrays(1, &gQuadVao);
    glGenBuffers(1, &gQuadVbo);
    glBindVertexArray(gQuadVao);
    glBindBuffer(GL_ARRAY_BUFFER, gQuadVbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(quadVertices), quadVertices, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (void *)0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float),
                          (void *)(2 * sizeof(float)));
    glBindVertexArray(0);

    gTexturesInited = true;
    // fprintf(stderr, "[GL] 视频纹理/Shader 初始化完成 (%dx%d)\n", video_width, video_height);
}

// ============================================================
// 每帧：ImageReader → EGLImage → OES → 2D 纹理
// ============================================================
static void updateVideoTextureForImGui()
{
    if (!gPlayerInited || !gImageReader)
        return;
    if (!gTexturesInited)
        initVideoTextures();

    AImage *image = nullptr;
    if (AImageReader_acquireLatestImage(gImageReader, &image) != AMEDIA_OK || !image)
        return;

    AHardwareBuffer *hwBuf = nullptr;
    AImage_getHardwareBuffer(image, &hwBuf);
    if (!hwBuf)
    {
        AImage_delete(image);
        return;
    }

    typedef void (*GL_EGLImageTargetTexture2DOES_Fn)(GLenum target, void *image);
    typedef EGLClientBuffer (*EGL_GetNativeClientBufferANDROID_Fn)(const struct AHardwareBuffer *buffer);

    static GL_EGLImageTargetTexture2DOES_Fn glEGLImageTargetTexture2DOES =
        reinterpret_cast<GL_EGLImageTargetTexture2DOES_Fn>(
            eglGetProcAddress("glEGLImageTargetTexture2DOES"));

    static EGL_GetNativeClientBufferANDROID_Fn eglGetNativeClientBufferANDROID =
        reinterpret_cast<EGL_GetNativeClientBufferANDROID_Fn>(
            eglGetProcAddress("eglGetNativeClientBufferANDROID"));

    if (eglGetNativeClientBufferANDROID == nullptr || glEGLImageTargetTexture2DOES == nullptr)
    {
        static bool warned = false;
        if (!warned)
        {
            fprintf(stderr, "[-] EGL/GL 扩展缺失\n");
            warned = true;
        }
        AImage_delete(image);
        return;
    }

    EGLClientBuffer clientBuffer = eglGetNativeClientBufferANDROID(hwBuf);
    if (!clientBuffer)
    {
        AImage_delete(image);
        return;
    }

    EGLDisplay dpy = currentEglDisplay();
    EGLImage eglImage = eglCreateImageKHR(dpy, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, clientBuffer, nullptr);
    if (eglImage == EGL_NO_IMAGE)
    {
        AImage_delete(image);
        return;
    }

    GLint oldFbo, oldView[4], oldScissor[4];
    GLboolean oldScissorOn, oldBlendOn, oldDepthOn, oldStencilOn;
    GLint oldActiveUnit, oldProgram;
    GLint oldOesTex, old2DTex;

    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &oldFbo);
    glGetIntegerv(GL_VIEWPORT, oldView);
    glGetIntegerv(GL_SCISSOR_BOX, oldScissor);
    glGetBooleanv(GL_SCISSOR_TEST, &oldScissorOn);
    glGetBooleanv(GL_BLEND, &oldBlendOn);
    glGetBooleanv(GL_DEPTH_TEST, &oldDepthOn);
    glGetBooleanv(GL_STENCIL_TEST, &oldStencilOn);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &oldActiveUnit);
    glGetIntegerv(GL_CURRENT_PROGRAM, &oldProgram);

    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_EXTERNAL_OES, &oldOesTex);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &old2DTex);

    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, gOesTextureId);
    glEGLImageTargetTexture2DOES(GL_TEXTURE_EXTERNAL_OES, (void *)eglImage);

    glBindFramebuffer(GL_FRAMEBUFFER, gBlitFboId);
    glViewport(0, 0, video_width, video_height);
    glUseProgram(gOesShaderProg);
    glUniform1i(glGetUniformLocation(gOesShaderProg, "uOesTexture"), 0);
    glBindVertexArray(gQuadVao);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glBindVertexArray(0);

    glBindTexture(GL_TEXTURE_EXTERNAL_OES, oldOesTex);
    glBindTexture(GL_TEXTURE_2D, old2DTex);
    glActiveTexture(oldActiveUnit);
    glBindFramebuffer(GL_FRAMEBUFFER, oldFbo);
    glViewport(oldView[0], oldView[1], oldView[2], oldView[3]);
    glScissor(oldScissor[0], oldScissor[1], oldScissor[2], oldScissor[3]);
    if (oldScissorOn)
        glEnable(GL_SCISSOR_TEST);
    else
        glDisable(GL_SCISSOR_TEST);
    if (oldBlendOn)
        glEnable(GL_BLEND);
    else
        glDisable(GL_BLEND);
    if (oldDepthOn)
        glEnable(GL_DEPTH_TEST);
    else
        glDisable(GL_DEPTH_TEST);
    if (oldStencilOn)
        glEnable(GL_STENCIL_TEST);
    else
        glDisable(GL_STENCIL_TEST);
    glUseProgram(oldProgram);

    eglDestroyImageKHR(dpy, eglImage);
    AImage_delete(image);
}

// ============================================================
// 播放器 初始化 / 关闭
// ============================================================
static void InitVideoPlayer(const char *video_path)
{
    if (gPlayerInited)
        return;

    int fd = open(video_path, O_RDONLY);
    if (fd < 0)
    {
        fprintf(stderr, "[-] 无法打开视频: %s", video_path);
        return;
    }
    off_t fileSize = lseek(fd, 0, SEEK_END);
    lseek(fd, 0, SEEK_SET);
    gVideoFd = fd;

    AMediaFormat *videoFormat = nullptr;
    AMediaFormat *audioFormat = nullptr;

    // ---------- 探测轨道 ----------
    {
        AMediaExtractor *probe = AMediaExtractor_new();
        AMediaExtractor_setDataSourceFd(probe, gVideoFd, 0, fileSize);
        int n = AMediaExtractor_getTrackCount(probe);
        for (int i = 0; i < n; i++)
        {
            AMediaFormat *fmt = AMediaExtractor_getTrackFormat(probe, i);
            const char *mime = nullptr;
            AMediaFormat_getString(fmt, AMEDIAFORMAT_KEY_MIME, &mime);

            // ★ 读时长
            int64_t d = 0;
            if (AMediaFormat_getInt64(fmt, AMEDIAFORMAT_KEY_DURATION, &d) && d > 0)
                if (d > gDurationUs.load())
                    gDurationUs = d;

            if (mime && strncmp(mime, "video/", 6) == 0 && videoFormat == nullptr)
            {
                videoFormat = fmt;
                int32_t w = 0, h = 0;
                AMediaFormat_getInt32(fmt, AMEDIAFORMAT_KEY_WIDTH, &w);
                AMediaFormat_getInt32(fmt, AMEDIAFORMAT_KEY_HEIGHT, &h);
                // AMediaFormat_setInt32(videoFormat, AMEDIAFORMAT_KEY_MAX_INPUT_SIZE, video_width * video_height * 3 / 2);
                // AMediaFormat_setInt32(videoFormat, AMEDIAFORMAT_KEY_COLOR_FORMAT, 16313345/*0x7F420888*/);  // COLOR_FormatSurface
                if (w > 0 && h > 0)
                {
                    video_width = w;
                    video_height = h;
                }
                videoCodec = AMediaCodec_createDecoderByType(mime);
                // fprintf(stderr, "[探测] 视频 %s %dx%d\n", mime, video_width, video_height);
            }
            else if (mime && strncmp(mime, "audio/", 6) == 0 && audioFormat == nullptr)
            {
                audioFormat = fmt;
                audioCodec = AMediaCodec_createDecoderByType(mime);
                // fprintf(stderr, "[探测] 音频 %s\n", mime);
            }
            else
            {
                AMediaFormat_delete(fmt);
            }
        }
        AMediaExtractor_delete(probe);
    }

    printf("[播放器] 时长 %.2f 秒\n", gDurationUs.load() / 1e6);

    // ---------- ImageReader ----------
    media_status_t st = AImageReader_newWithUsage(
        video_width, video_height, AIMAGE_FORMAT_PRIVATE,
        AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE, 3, &gImageReader);
    if (st != AMEDIA_OK || gImageReader == nullptr)
    {
        fprintf(stderr, "[-] ImageReader 创建失败 (%d)\n", st);
        return;
    }
    AImageReader_getWindow(gImageReader, &gReaderWindow);
    // fprintf(stderr, "[Init] gReaderWindow = %p\n", (void *)gReaderWindow);
    if (!gReaderWindow)
    {
        fprintf(stderr, "[-] gReaderWindow == nullptr\n");
        return;
    }
    ANativeWindow_acquire(gReaderWindow);

    // ---------- Video codec ----------
    media_status_t cs;
    if (videoCodec && videoFormat)
    {
        cs = AMediaCodec_configure(videoCodec, videoFormat, gReaderWindow, NULL, 0);
        if (cs != AMEDIA_OK)
        {
            fprintf(stderr, "[-] video configure 失败: %d\n", cs);
            AMediaCodec_delete(videoCodec);
            videoCodec = nullptr; // ★ 关键：置空，防止后面 start
        }
        AMediaFormat_delete(videoFormat);
        videoFormat = nullptr;
    }
    // printf("[播放器] 视频解码器已创建: videoCodec=%d,%d\n", videoCodec, cs);

    // ---------- Audio codec ----------
    if (audioCodec && audioFormat)
    {
        cs = AMediaCodec_configure(audioCodec, audioFormat, NULL, NULL, 0);
        if (cs != AMEDIA_OK)
        {
            fprintf(stderr, "[-] audio configure 失败: %d\n", cs);
            AMediaCodec_delete(audioCodec);
            audioCodec = nullptr;
        }
        AMediaFormat_delete(audioFormat);
        audioFormat = nullptr;
    }
    // printf("[播放器] 音频解码器已创建: audioCodec=%d,%d\n", audioCodec, cs);
    if (videoCodec)
    {
        st = AMediaCodec_start(videoCodec);
        if (st != AMEDIA_OK)
        {
            fprintf(stderr, "[-] video start 失败: %d\n", st);
            AMediaCodec_delete(videoCodec);
            videoCodec = nullptr;
        }
    }

    if (audioCodec)
    {
        st = AMediaCodec_start(audioCodec);
        if (st != AMEDIA_OK)
        {
            fprintf(stderr, "[-] audio start 失败: %d\n", st);
            AMediaCodec_delete(audioCodec);
            audioCodec = nullptr;
        }
    }

    // ---------- 启动线程 ----------
    gIsPlaying = true;
    gPaused = false;
    gSeekVideoUs = -1;
    gSeekAudioUs = -1;
    gCurrentPosUs = 0;

    if (audioCodec)
    {
        AudioThreadArgs *a = new AudioThreadArgs{fd, fileSize};
        if (pthread_create(&gAudioThread, nullptr, audio_thread_func, a) == 0)
        {
            gAudioThreadRunning = true;
            pthcount++;
        }
        else
            delete a;
    }
    if (videoCodec)
    {
        if (pthread_create(&gVideoThread, nullptr, video_decode_thread_func, &gVideoFd) == 0)
        {
            gVideoThreadRunning = true;
            pthcount++;
        }
    }

    gPlayerInited = true;
    // fprintf(stderr, "[播放器] 初始化完成: %s\n", video_path);
}

static void ShutdownVideoPlayer()
{
    if (!gPlayerInited)
        return;

    gIsPlaying = false;
    {
        std::lock_guard<std::mutex> lk(g_slMutex);
        g_slCond.notify_all();
    }

    if (gVideoThreadRunning)
    {
        pthread_join(gVideoThread, nullptr);
        gVideoThreadRunning = false;
    }
    if (gAudioThreadRunning)
    {
        pthread_join(gAudioThread, nullptr);
        gAudioThreadRunning = false;
    }

    if (videoCodec)
    {
        AMediaCodec_stop(videoCodec);
        AMediaCodec_delete(videoCodec);
        videoCodec = nullptr;
    }
    if (audioCodec)
    {
        AMediaCodec_stop(audioCodec);
        AMediaCodec_delete(audioCodec);
        audioCodec = nullptr;
    }

    DestroyOpenSL();

    if (gReaderWindow)
    {
        ANativeWindow_release(gReaderWindow);
        gReaderWindow = nullptr;
    }
    if (gImageReader)
    {
        AImageReader_delete(gImageReader);
        gImageReader = nullptr;
    }

    if (gTexturesInited)
    {
        glDeleteTextures(1, &gOesTextureId);
        gOesTextureId = 0;
        glDeleteTextures(1, &gVideoTextureId);
        gVideoTextureId = 0;
        glDeleteFramebuffers(1, &gBlitFboId);
        gBlitFboId = 0;
        glDeleteProgram(gOesShaderProg);
        gOesShaderProg = 0;
        glDeleteVertexArrays(1, &gQuadVao);
        gQuadVao = 0;
        glDeleteBuffers(1, &gQuadVbo);
        gQuadVbo = 0;
        gTexturesInited = false;
    }

    if (gVideoFd >= 0)
    {
        close(gVideoFd);
        gVideoFd = -1;
    }

    gPlayerInited = false;
    fprintf(stderr, "[播放器] 已关闭\n");
}
// ============================================================
// 时间格式化
// ============================================================
static void FormatTime(double sec, char *out, size_t outSize)
{
    if (sec < 0)
        sec = 0;
    int total = (int)sec;
    int h = total / 3600;
    int m = (total / 60) % 60;
    int s = total % 60;
    if (h > 0)
        snprintf(out, outSize, "%d:%02d:%02d", h, m, s);
    else
        snprintf(out, outSize, "%02d:%02d", m, s);
}
// ============================================================
// 在文件里加这几个辅助函数（放在使用前）
static void DrawPlayIcon(ImDrawList *dl, ImVec2 c, float s, ImU32 col)
{
    // 实心三角形 ▶
    ImVec2 p1 = ImVec2(c.x - s * 0.45f, c.y - s * 0.65f);
    ImVec2 p2 = ImVec2(c.x - s * 0.45f, c.y + s * 0.65f);
    ImVec2 p3 = ImVec2(c.x + s * 0.65f, c.y);
    dl->AddTriangleFilled(p1, p2, p3, col);
}

static void DrawPauseIcon(ImDrawList *dl, ImVec2 c, float s, ImU32 col)
{
    // 两条竖线 ⏸
    float w = s * 0.35f;
    float h = s * 1.3f;
    dl->AddRectFilled(ImVec2(c.x - w * 1.2f, c.y - h * 0.5f),
                      ImVec2(c.x - w * 0.2f, c.y + h * 0.5f), col);
    dl->AddRectFilled(ImVec2(c.x + w * 0.2f, c.y - h * 0.5f),
                      ImVec2(c.x + w * 1.2f, c.y + h * 0.5f), col);
}

static void DrawStopIcon(ImDrawList *dl, ImVec2 c, float s, ImU32 col)
{
    // 方块 ⏹
    float h = s * 0.55f;
    dl->AddRectFilled(ImVec2(c.x - h, c.y - h), ImVec2(c.x + h, c.y + h), col);
}

// 通用：画一个带图标的按钮
static bool IconButton(const char *id, bool isPlayIcon, bool isPauseIcon,
                       bool isStopIcon, ImVec2 size)
{
    bool pressed = ImGui::Button(id, size);
    ImVec2 mn = ImGui::GetItemRectMin();
    ImVec2 mx = ImGui::GetItemRectMax();
    ImVec2 c((mn.x + mx.x) * 0.5f, (mn.y + mx.y) * 0.5f);
    float w = mx.x - mn.x;
    float h = mx.y - mn.y;
    float s = (w < h ? w : h) * 0.35f;
    // float s = ImMin(mx.x - mn.x, mx.y - mn.y) * 0.35f;
    ImU32 col = ImGui::GetColorU32(ImGuiCol_Text);

    ImDrawList *dl = ImGui::GetWindowDrawList();
    if (isPlayIcon)
        DrawPlayIcon(dl, c, s, col);
    if (isPauseIcon)
        DrawPauseIcon(dl, c, s, col);
    if (isStopIcon)
        DrawStopIcon(dl, c, s, col);
    return pressed;
}

// 解析 LRC： [mm:ss.xx] 或 [mm:ss.xxx] 文本
static void LoadLRC(const char *path)
{
    FILE *fp = fopen(path, "r");
    if (!fp)
    {
        fprintf(stderr, "[-] 无法打开 LRC: %s\n", path);
        return;
    }

    std::vector<SubtitleLine> lines;
    char buf[1024];
    while (fgets(buf, sizeof(buf), fp))
    {
        // 跳过空行和元信息 [ti:] [ar:] [al:] [by:]
        if (buf[0] != '[')
            continue;
        if (buf[1] == 't' || buf[1] == 'a' || buf[1] == 'b')
            continue;

        // 找所有 [mm:ss.xx] 前缀（一行可能有多时间标签）
        std::vector<int64_t> times;
        char *p = buf;
        while (*p == '[')
        {
            int m = 0, s = 0, ms = 0;
            if (sscanf(p, "[%d:%d.%d]", &m, &s, &ms) == 3)
            {
                // ms 可能是 2 位（百分秒）或 3 位（毫秒）
                int msDigits = 0;
                const char *dot = strchr(p, '.');
                if (dot)
                {
                    const char *q = dot + 1;
                    while (*q >= '0' && *q <= '9')
                    {
                        msDigits++;
                        q++;
                    }
                }
                if (msDigits == 2)
                    ms *= 10;
                times.push_back((int64_t)m * 60 * 1000000ll + (int64_t)s * 1000000ll + (int64_t)ms * 1000ll);
                p = strchr(p, ']');
                if (!p)
                    break;
                p++;
            }
            else
            {
                break;
            }
        }
        if (times.empty())
            continue;

        // 剩下的部分是文本
        std::string text(p ? p : "");
        // 去掉尾部换行
        while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
            text.pop_back();
        if (text.empty())
            continue;

        for (auto t : times)
            lines.push_back({t, 0, text});
    }
    fclose(fp);

    // 排序
    std::sort(lines.begin(), lines.end(),
              [](const SubtitleLine &a, const SubtitleLine &b)
              { return a.startUs < b.startUs; });

    // LRC 没有结束时间：用下一条的 start 作为结束，最后一条给 5 秒
    for (size_t i = 0; i < lines.size(); i++)
    {
        if (i + 1 < lines.size())
            lines[i].endUs = lines[i + 1].startUs;
        else
            lines[i].endUs = lines[i].startUs + 5 * 1000000ll;
    }

    {
        std::lock_guard<std::mutex> lk(gSubMutex);
        gSubtitles = std::move(lines);
    }
    fprintf(stderr, "[字幕] LRC 加载 %zu 行: %s\n", gSubtitles.size(), path);
}

// 解析 SRT： 00:00:01,000 --> 00:00:04,000  文本
static int64_t ParseSrtTime(const char *s)
{
    int h = 0, m = 0, sec = 0, ms = 0;
    if (sscanf(s, "%d:%d:%d,%d", &h, &m, &sec, &ms) != 4)
        return -1;
    return (int64_t)h * 3600 * 1000000ll + (int64_t)m * 60 * 1000000ll +
           (int64_t)sec * 1000000ll + (int64_t)ms * 1000ll;
}

static void LoadSRT(const char *path)
{
    FILE *fp = fopen(path, "r");
    if (!fp)
    {
        fprintf(stderr, "[-] 无法打开 SRT: %s\n", path);
        return;
    }

    std::vector<SubtitleLine> lines;
    char buf[2048];
    int64_t curStart = -1, curEnd = -1;
    std::string curText;

    auto flush = [&]()
    {
        if (curStart >= 0 && !curText.empty())
            lines.push_back({curStart, curEnd, curText});
        curStart = curEnd = -1;
        curText.clear();
    };

    while (fgets(buf, sizeof(buf), fp))
    {
        // 去掉尾部换行
        std::string line(buf);
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r'))
            line.pop_back();

        if (line.empty())
        {
            flush();
            continue;
        }

        // 时间行： 00:00:01,000 --> 00:00:04,000
        if (line.find("-->") != std::string::npos)
        {
            char t1[32] = {0}, t2[32] = {0};
            if (sscanf(line.c_str(), "%31s --> %31s", t1, t2) == 2)
            {
                curStart = ParseSrtTime(t1);
                curEnd = ParseSrtTime(t2);
            }
        }
        else if (curStart >= 0)
        {
            if (!curText.empty())
                curText += "\n";
            curText += line;
        }
        // 否则是序号行，忽略
    }
    flush();
    fclose(fp);

    std::sort(lines.begin(), lines.end(),
              [](const SubtitleLine &a, const SubtitleLine &b)
              { return a.startUs < b.startUs; });

    {
        std::lock_guard<std::mutex> lk(gSubMutex);
        gSubtitles = std::move(lines);
    }
    fprintf(stderr, "[字幕] SRT 加载 %zu 行: %s\n", gSubtitles.size(), path);
}

static void LoadSubtitle(const char *path)
{
    const char *ext = strrchr(path, '.');
    if (!ext)
        return;
    if (strcasecmp(ext, ".lrc") == 0)
        LoadLRC(path);
    else if (strcasecmp(ext, ".srt") == 0)
        LoadSRT(path);
    else
        fprintf(stderr, "[-] 不支持的字幕格式: %s\n", ext);
}

// 返回当前时间对应的字幕文本；没有则返回空
static std::string GetCurrentSubtitle(int64_t posUs)
{
    std::lock_guard<std::mutex> lk(gSubMutex);
    if (gSubtitles.empty())
        return "";

    // 二分找最后一个 startUs <= posUs 的行
    auto it = std::upper_bound(gSubtitles.begin(), gSubtitles.end(), posUs,
                               [](int64_t t, const SubtitleLine &s)
                               { return t < s.startUs; });
    if (it == gSubtitles.begin())
        return "";
    --it;

    if (posUs >= it->startUs && posUs < it->endUs)
        return it->text;
    return "";
}
// 主渲染循环
// ============================================================
int main(int argc, char **argv)
{
    static bool showControls = true;
    printf("--- Player start (Win10 style) ---\n");
    if (argc < 2)
    {
        fprintf(stderr, "usage: %s <video>\n", argv[0]);
        return 1;
    }

    android::AImGui imgui(android::AImGui::Options{
        .renderType = android::AImGui::RenderType::RenderNative,
        .autoUpdateOrientation = true});

    bool state = true, showDemoWindow = false, showAnotherWindow = false;
    ImVec4 clearColor(0.45f, 0.55f, 0.60f, 1.00f);

    if (!imgui)
    {
        fprintf(stderr, "[-] ImGui initialization failed\n");
        return -1;
    }

    std::thread processInputEventThread([&]
                                        {
        while (state)
        {
            imgui.ProcessInputEvent();
            std::this_thread::sleep_for(std::chrono::microseconds(1));
        } });

    videoPath = argv[1];
    InitVideoPlayer(videoPath);
    // 字幕文件：同目录同名 .lrc / .srt
    {
        char subPath[512];
        const char *dot = strrchr(videoPath, '.');
        if (dot)
        {
            size_t baseLen = dot - videoPath;
            // 优先 .lrc
            snprintf(subPath, sizeof(subPath), "%.*s.lrc", (int)baseLen, videoPath);
            FILE *f = fopen(subPath, "r");
            if (f)
            {
                fclose(f);
                LoadSubtitle(subPath);
            }
            else
            {
                snprintf(subPath, sizeof(subPath), "%.*s.srt", (int)baseLen, videoPath);
                f = fopen(subPath, "r");
                if (f)
                {
                    fclose(f);
                    LoadSubtitle(subPath);
                }
            }
        }
    }
    // ★ 进度条拖动状态
    static bool dragging = false;
    static float dragValue = 0.0f;
      bool fontLoaded = true;
 if (fontLoaded)
        {
            ImGuiIO &io = ImGui::GetIO();
            ImFontConfig cfg;
            cfg.FontNo = 2; // 简体中文 face
            ImFont *font = io.Fonts->AddFontFromFileTTF(
                "/system/fonts/NotoSansCJK-Regular.ttc",
                24.0f, &cfg,
                io.Fonts->GetGlyphRangesChineseFull());
            if (font)
            {
                io.FontDefault = font;
                fprintf(stderr, "[字体] 加载成功\n");
            }
            else
            {
                fprintf(stderr, "[-] 字体加载失败\n");
            }
            /*ImGuiIO &io = ImGui::GetIO();
            // 加载中文字体（路径注意：Windows 下需用双反斜杠 \\ 或正斜杠 /）
            // 第二个参数为像素大小，传 0.0f 或不传（新版）表示按需动态缩放
            ImFont *myFont = io.Fonts->AddFontFromFileTTF("/data/etc/simsun.ttc", 18.0f);
            // 建议检查是否加载成功
            IM_ASSERT(myFont != nullptr);
            io.FontDefault = myFont;*/


            
            fontLoaded = false; // 只加载一次
            printf("[字体] 中文字体加载成功\n");
        }

    while (state && pthcount)
    {
        updateVideoTextureForImGui();
        imgui.BeginFrame();
        if (showDemoWindow)
            ImGui::ShowDemoWindow(&showDemoWindow);

        {

            ImGui::SetNextWindowSize(ImVec2(720, 480), ImGuiCond_FirstUseEver);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
            // ImGui::Begin(videoPath, &state);
            ImGui::Begin("字体"/*videoPath*/, &state,
                         ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
            // 记录视频区域左上角，控制条要用
            ImVec2 videoOrigin = ImGui::GetCursorScreenPos();
            ImVec2 avail = ImGui::GetContentRegionAvail();

            if (gVideoTextureId != 0)
            {
                ImVec2 avail = ImGui::GetContentRegionAvail();
                // avail.y = std::max(60.0f, avail.y - 90.0f); // 给控制条留空间
                ImGui::Image((ImTextureID)(intptr_t)gVideoTextureId,
                             avail, ImVec2(0, 0), ImVec2(1, 1));
            }
            else
            {
                ImGui::TextDisabled("Loading video stream...");
            }

            // ---------- 字幕/歌词叠加 ----------
            // ---------- 字幕/歌词叠加（三行，中间高亮） ----------
            if (gSubtitleEnabled && gVideoTextureId != 0)
            {
                // 找当前行索引
                int curIdx = -1;
                {
                    std::lock_guard<std::mutex> lk(gSubMutex);
                    if (!gSubtitles.empty())
                    {
                        int64_t posUs = gCurrentPosUs.load();
                        auto it = std::upper_bound(gSubtitles.begin(), gSubtitles.end(), posUs,
                                                   [](int64_t t, const SubtitleLine &s)
                                                   { return t < s.startUs; });
                        if (it != gSubtitles.begin())
                        {
                            --it;
                            if (posUs >= it->startUs && posUs < it->endUs)
                                curIdx = (int)(it - gSubtitles.begin());
                        }
                    }

                    if (curIdx >= 0)
                    {
                        ImDrawList *dl = ImGui::GetWindowDrawList();

                        // 三行内容
                        const char *prevText = (curIdx > 0) ? gSubtitles[curIdx - 1].text.c_str() : "";
                        const char *curText = gSubtitles[curIdx].text.c_str();
                        const char *nextText = (curIdx + 1 < (int)gSubtitles.size())
                                                   ? gSubtitles[curIdx + 1].text.c_str()
                                                   : "";

                        // 字体与行高
                        ImGuiIO &io = ImGui::GetIO();
                        float lineH = ImGui::GetTextLineHeight();
                        float pad = 6.0f;
                        float totalH = lineH * 3 + pad * 2;

                        // 底部基准：视频底部上方
                        float bottomMargin = showControls ? 40.0f : 12.0f;
                        float baseY = videoOrigin.y + avail.y - totalH - bottomMargin;
                        float centerX = videoOrigin.x + avail.x * 0.5f;

                        // 颜色
                        ImU32 colPrev = IM_COL32(180, 180, 180, 220); // 灰
                        ImU32 colCur = IM_COL32(255, 220, 0, 255);    // 黄
                        ImU32 colNext = IM_COL32(180, 180, 180, 220); // 灰
                        ImU32 shadow = IM_COL32(0, 0, 0, 220);

                        auto drawCentered = [&](const char *text, ImU32 color, float y, float scale)
                        {
                            if (!text || !*text)
                            {
                                // fprintf(stderr, "[字幕] drawCentered: text is null or empty\n");
                                return;
                            }
                            ImVec2 sz = ImGui::CalcTextSize(text);
                            ImVec2 pos(centerX - sz.x * scale * 0.5f, y);
                            // 阴影
                            /*for (int dx = -1; dx <= 1; dx++)
                                for (int dy = -1; dy <= 1; dy++)
                                    if (dx || dy)
                                        dl->AddText(pos, color, text);*/
                            /*dl->AddText(io.FontDefault, io.FontDefault->FontSize * scale,
                                        ImVec2(pos.x + dx, pos.y + dy),
                                        shadow, text);*/
                            // 主体
                            /*dl->AddText(io.FontDefault, io.FontDefault->FontSize * scale,
                                        pos, color, text);*/
                        };

                        // 上一行
                        drawCentered(prevText, colPrev, baseY, 1.0f);
                        // 当前行（放大 + 高亮）
                        drawCentered(curText, colCur,
                                     baseY + lineH + pad, 1.25f);
                        // 下一行
                        drawCentered(nextText, colNext,
                                     baseY + lineH * 2 + pad * 2 + 6.0f, 1.0f);
                    }
                }
            }
            if (showControls)
            {
                const float barH = 36.0f;
                ImVec2 barPos(videoOrigin.x, videoOrigin.y + avail.y - barH);
                ImVec2 barSize(avail.x, barH);

                // 半透明黑底
                ImDrawList *dl = ImGui::GetWindowDrawList();
                dl->AddRectFilled(barPos,
                                  ImVec2(barPos.x + barSize.x, barPos.y + barSize.y),
                                  IM_COL32(0, 0, 0, 160));

                // 控件基线：barPos 向内缩 4px
                ImGui::SetCursorScreenPos(ImVec2(barPos.x + 4, barPos.y + 4));

                // ---- Pause / Play ----
                float btnW = 64.0f;

                // ---- Play / Pause ----
                if (IconButton("##playpause", !gPaused, gPaused, false, ImVec2(btnW, 0)))
                {
                    gPaused = !gPaused;
                    fprintf(stderr, "[UI] %s\n", gPaused ? "Pause" : "Play");
                }

                // ---- Stop ----
                ImGui::SameLine(0, 4);
                if (IconButton("##stop", false, false, true, ImVec2(btnW, 0)))
                {
                    gPaused = true;
                    gSeekVideoUs = 0;
                    gSeekAudioUs = 0;
                    gCurrentPosUs = 0;
                    dragValue = 0.0f;
                    fprintf(stderr, "[UI] Stop -> 0\n");
                }
                //
                ImGui::SameLine(0, 4);
                if (ImGui::Button(gSubtitleEnabled ? "Sub" : "SubOff", ImVec2(48, 0)))
                    gSubtitleEnabled = !gSubtitleEnabled;
                // ---- 时间 ----
                // ---- 时间字符串 ----
                char curBuf[32], durBuf[32];
                double curSec = (double)gCurrentPosUs.load() / 1e6;
                double durSec = (double)gDurationUs.load() / 1e6;
                if (durSec <= 0.0)
                    durSec = 1.0;
                if (!dragging)
                    dragValue = (float)curSec;

                FormatTime(curSec, curBuf, sizeof(curBuf));
                FormatTime(durSec, durBuf, sizeof(durBuf));
                char timeText[80];
                snprintf(timeText, sizeof(timeText), "%s / %s", curBuf, durBuf);

                // 预估时间文字宽度
                float timeW = ImGui::CalcTextSize(timeText).x + 8.0f;

                // ---- 进度条（占剩余宽度，预留时间） ----
                ImGui::SameLine(0, 8);
                float used = ImGui::GetCursorScreenPos().x - barPos.x;
                float sliderW = barSize.x - used - timeW - 8.0f;
                if (sliderW < 80.0f)
                    sliderW = 80.0f;

                ImGui::SetNextItemWidth(sliderW);
                ImGui::SliderFloat("##seek", &dragValue, 0.0f, (float)durSec, "",
                                   ImGuiSliderFlags_NoInput);

                if (ImGui::IsItemActivated())
                    dragging = true;
                if (ImGui::IsItemDeactivatedAfterEdit())
                {
                    dragging = false;
                    int64_t targetUs = (int64_t)(dragValue * 1e6);
                    gSeekVideoUs = targetUs;
                    gSeekAudioUs = targetUs;
                    gCurrentPosUs = targetUs;
                    fprintf(stderr, "转到 -> %.2f s\n", dragValue);
                }

                // ---- 时间放进度条右边 ----
                ImGui::SameLine(0, 8);
                ImGui::AlignTextToFramePadding();
                ImGui::TextUnformatted(timeText);
            }
            // ---------- 点击视频区域切换控制条 ----------
            ImGui::SetCursorScreenPos(videoOrigin);
            if (ImGui::InvisibleButton("##video_click", avail))
                showControls = !showControls;
            ImGui::End();
        }

        if (showAnotherWindow)
        {
            ImGui::Begin("Another Window", &showAnotherWindow);
            ImGui::Text("Hello from another window!\n");
            if (ImGui::Button("Close Me"))
                showAnotherWindow = false;
            ImGui::End();
        }

        imgui.EndFrame();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    state = false;
    ShutdownVideoPlayer();

    if (processInputEventThread.joinable())
        processInputEventThread.join();
    return 0;
}