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
        LogInfo("[-] slCreateEngine 失败");
        return false;
    }
    if ((*g_slEngineObj)->Realize(g_slEngineObj, SL_BOOLEAN_FALSE) != SL_RESULT_SUCCESS)
    {
        LogInfo("[-] engine Realize 失败");
        goto fail;
    }
    if ((*g_slEngineObj)->GetInterface(g_slEngineObj, SL_IID_ENGINE, &g_slEngine) != SL_RESULT_SUCCESS)
    {
        LogInfo("[-] GetInterface ENGINE 失败");
        goto fail;
    }
    if ((*g_slEngine)->CreateOutputMix(g_slEngine, &g_slOutputMixObj, 0, nullptr, nullptr) != SL_RESULT_SUCCESS)
    {
        LogInfo("[-] CreateOutputMix 失败");
        goto fail;
    }
    if ((*g_slOutputMixObj)->Realize(g_slOutputMixObj, SL_BOOLEAN_FALSE) != SL_RESULT_SUCCESS)
    {
        LogInfo("[-] outputMix Realize 失败");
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
            LogInfo("[-] CreateAudioPlayer 失败");
            goto fail;
        }
        if ((*g_slPlayerObj)->Realize(g_slPlayerObj, SL_BOOLEAN_FALSE) != SL_RESULT_SUCCESS)
        {
            LogInfo("[-] player Realize 失败");
            goto fail;
        }
        if ((*g_slPlayerObj)->GetInterface(g_slPlayerObj, SL_IID_PLAY, &g_slPlay) != SL_RESULT_SUCCESS)
        {
            LogInfo("[-] GetInterface PLAY 失败");
            goto fail;
        }
        if ((*g_slPlayerObj)->GetInterface(g_slPlayerObj, SL_IID_ANDROIDSIMPLEBUFFERQUEUE, &g_slQueue) != SL_RESULT_SUCCESS)
        {
            LogInfo("[-] GetInterface BUFQUEUE 失败");
            goto fail;
        }
        if ((*g_slQueue)->RegisterCallback(g_slQueue, sl_buffer_queue_callback, nullptr) != SL_RESULT_SUCCESS)
        {
            LogInfo("[-] RegisterCallback 失败");
            goto fail;
        }
        if ((*g_slPlay)->SetPlayState(g_slPlay, SL_PLAYSTATE_PLAYING) != SL_RESULT_SUCCESS)
        {
            LogInfo("[-] SetPlayState 失败");
            goto fail;
        }
    }

    g_slInited = true;
    LogInfo("[OpenSL] 初始化成功: %d Hz, %d ch", sampleRate, channels);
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
    LogInfo("[音频线程] 启动...");
    AudioThreadArgs *args = (AudioThreadArgs *)arg;

    int extractorFd = dup(args->fd);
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
            audioTrackIdx = i;
            AMediaExtractor_selectTrack(audioExtractor, i);
            AMediaFormat_delete(fmt);
            break;
        }
        AMediaFormat_delete(fmt);
    }

    if (audioTrackIdx == -1)
    {
        AMediaExtractor_delete(audioExtractor);
        close(extractorFd);
        delete args;
        return nullptr;
    }

    AMediaCodecBufferInfo aInfo;
    bool audioInputEOS = false;
    bool audioOutputEOS = false;
    bool slReady = false;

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
            LogInfo("[音频] seek -> %.3f s", seekTo / 1e6);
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
        if (!audioInputEOS)
        {
            int activeTrack = AMediaExtractor_getSampleTrackIndex(audioExtractor);
            if (activeTrack == audioTrackIdx)
            {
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
                        audioInputEOS = true;
                    }
                    else
                    {
                        int64_t pts = AMediaExtractor_getSampleTime(audioExtractor);
                        AMediaCodec_queueInputBuffer(audioCodec, inIdx, 0, sampleSize, pts, 0);
                        AMediaExtractor_advance(audioExtractor);
                    }
                }
            }
            else if (activeTrack == -1)
            {
                ssize_t inIdx = AMediaCodec_dequeueInputBuffer(audioCodec, 1000);
                if (inIdx >= 0)
                    AMediaCodec_queueInputBuffer(audioCodec, inIdx, 0, 0, 0,
                                                 AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
                audioInputEOS = true;
            }
        }

        // ---------- 取输出 ----------
        ssize_t outAIdx = AMediaCodec_dequeueOutputBuffer(audioCodec, &aInfo, 1000);
        if (outAIdx >= 0)
        {
            if (aInfo.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM)
                audioOutputEOS = true;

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
                    AMediaFormat_getInt32(outFmt, AMEDIAFORMAT_KEY_PCM_ENCODING, &pcmEncoding);
                    AMediaFormat_delete(outFmt);
                }

                LogInfo("[音频] codec 真实输出: %d Hz, %d ch, PCM encoding=%d",
                        actualSampleRate, actualChannelCount, pcmEncoding);

                if (actualChannelCount < 1 || actualChannelCount > 2)
                {
                    LogInfo("[音频] 声道数 %d 不支持，降级 stereo", actualChannelCount);
                    actualChannelCount = 2;
                }
                if (pcmEncoding != 2)
                {
                    LogInfo("[音频] PCM encoding=%d 不是 16bit，OpenSL 输出可能异常", pcmEncoding);
                }

                if (!InitOpenSL(actualSampleRate, actualChannelCount))
                    LogInfo("[-] OpenSL 初始化失败，本次将静音播放");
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
                            LogInfo("[-] SL Enqueue 失败: %u", (unsigned)r);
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
    LogInfo("[音频线程] 安全退出。");
    return nullptr;
}

// ============================================================
// 视频线程
// ============================================================
static void *video_decode_thread_func(void *arg)
{
    LogInfo("[视频解码线程] 启动...");
    int srcFd = *(int *)arg;
    int fd = dup(srcFd);
    off_t fileSize = lseek(fd, 0, SEEK_END);
    lseek(fd, 0, SEEK_SET);

    AMediaExtractor *videoExtractor = AMediaExtractor_new();
    AMediaExtractor_setDataSourceFd(videoExtractor, fd, 0, fileSize);

    int videoTrackIdx = -1;
    int numTracks = AMediaExtractor_getTrackCount(videoExtractor);
    for (int i = 0; i < numTracks; i++)
    {
        AMediaFormat *fmt = AMediaExtractor_getTrackFormat(videoExtractor, i);
        const char *mime = nullptr;
        AMediaFormat_getString(fmt, AMEDIAFORMAT_KEY_MIME, &mime);
        if (mime && strncmp(mime, "video/", 6) == 0)
        {
            videoTrackIdx = i;
            AMediaExtractor_selectTrack(videoExtractor, i);
            AMediaFormat_delete(fmt);
            break;
        }
        AMediaFormat_delete(fmt);
    }

    AMediaCodecBufferInfo vInfo;
    bool videoInputEOS = false;
    bool videoOutputEOS = false;
    int64_t startTimeUs = getNowUs();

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
            LogInfo("[视频] seek -> %.3f s", seekTo / 1e6);
            AMediaCodec_flush(videoCodec);
            AMediaExtractor_seekTo(videoExtractor, seekTo, AMEDIAEXTRACTOR_SEEK_CLOSEST_SYNC);
            videoInputEOS = false;
            videoOutputEOS = false;
            startTimeUs = getNowUs() - seekTo;
            gCurrentPosUs = seekTo;
        }

        // ---------- 喂输入 ----------
        if (!videoInputEOS)
        {
            int activeTrack = AMediaExtractor_getSampleTrackIndex(videoExtractor);
            if (activeTrack == videoTrackIdx)
            {
                ssize_t inIdx = AMediaCodec_dequeueInputBuffer(videoCodec, 1000);
                if (inIdx >= 0)
                {
                    size_t bufSize = 0;
                    uint8_t *buf = AMediaCodec_getInputBuffer(videoCodec, inIdx, &bufSize);
                    ssize_t sampleSize = AMediaExtractor_readSampleData(videoExtractor, buf, bufSize);
                    if (sampleSize < 0)
                    {
                        AMediaCodec_queueInputBuffer(videoCodec, inIdx, 0, 0, 0,
                                                     AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
                        videoInputEOS = true;
                    }
                    else
                    {
                        int64_t pts = AMediaExtractor_getSampleTime(videoExtractor);
                        AMediaCodec_queueInputBuffer(videoCodec, inIdx, 0, sampleSize, pts, 0);
                        AMediaExtractor_advance(videoExtractor);
                    }
                }
            }
            else if (activeTrack == -1)
            {
                ssize_t inIdx = AMediaCodec_dequeueInputBuffer(videoCodec, 1000);
                if (inIdx >= 0)
                    AMediaCodec_queueInputBuffer(videoCodec, inIdx, 0, 0, 0,
                                                 AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
                videoInputEOS = true;
            }
        }

        // ---------- 取输出 ----------
        ssize_t outVIdx = AMediaCodec_dequeueOutputBuffer(videoCodec, &vInfo, 1000);
        if (outVIdx >= 0)
        {
            if (vInfo.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM)
                videoOutputEOS = true;

            gCurrentPosUs = vInfo.presentationTimeUs;   // ★ 更新播放位置

            int64_t elapsed = getNowUs() - startTimeUs;
            int64_t sleepUs = vInfo.presentationTimeUs - elapsed;
            if (sleepUs > 0 && !gPaused.load())
                usleep((useconds_t)sleepUs);

            AMediaCodec_releaseOutputBuffer(videoCodec, outVIdx, true);
        }
    }

    AMediaExtractor_delete(videoExtractor);
    close(fd);
    LogInfo("[视频解码线程] 安全退出。");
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
        LogInfo("[-] FBO INCOMPLETE");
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
        -1,  1, 0, 0,
        -1, -1, 0, 1,
         1, -1, 1, 1,
        -1,  1, 0, 0,
         1, -1, 1, 1,
         1,  1, 1, 0,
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
    LogInfo("[GL] 视频纹理/Shader 初始化完成 (%dx%d)", video_width, video_height);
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
            LogInfo("[-] EGL/GL 扩展缺失");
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
    EGLImage eglImage = eglCreateImage(dpy, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, clientBuffer, nullptr);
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
    if (oldScissorOn) glEnable(GL_SCISSOR_TEST); else glDisable(GL_SCISSOR_TEST);
    if (oldBlendOn)   glEnable(GL_BLEND);        else glDisable(GL_BLEND);
    if (oldDepthOn)   glEnable(GL_DEPTH_TEST);   else glDisable(GL_DEPTH_TEST);
    if (oldStencilOn) glEnable(GL_STENCIL_TEST); else glDisable(GL_STENCIL_TEST);
    glUseProgram(oldProgram);

    eglDestroyImage(dpy, eglImage);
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
        LogInfo("[-] 无法打开视频: %s", video_path);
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
        AMediaExtractor_setDataSourceFd(probe, dup(fd), 0, fileSize);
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
                if (w > 0 && h > 0)
                {
                    video_width = w;
                    video_height = h;
                }
                videoCodec = AMediaCodec_createDecoderByType(mime);
                LogInfo("[探测] 视频 %dx%d", video_width, video_height);
            }
            else if (mime && strncmp(mime, "audio/", 6) == 0 && audioFormat == nullptr)
            {
                audioFormat = fmt;
                audioCodec = AMediaCodec_createDecoderByType(mime);
            }
            else
            {
                AMediaFormat_delete(fmt);
            }
        }
        AMediaExtractor_delete(probe);
    }

    LogInfo("[播放器] 时长 %.2f 秒", gDurationUs.load() / 1e6);

    // ---------- ImageReader ----------
    media_status_t st = AImageReader_newWithUsage(
        video_width, video_height, AIMAGE_FORMAT_PRIVATE,
        AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE, 3, &gImageReader);
    if (st != AMEDIA_OK || gImageReader == nullptr)
    {
        LogInfo("[-] ImageReader 创建失败 (%d)", st);
        return;
    }
    AImageReader_getWindow(gImageReader, &gReaderWindow);
    ANativeWindow_acquire(gReaderWindow);

    // ---------- Video codec ----------
    if (videoCodec && videoFormat)
    {
        media_status_t cs = AMediaCodec_configure(videoCodec, videoFormat, gReaderWindow, NULL, 0);
        if (cs != AMEDIA_OK)
            LogInfo("[-] video configure 失败: %d", cs);
        AMediaFormat_delete(videoFormat);
        videoFormat = nullptr;
    }

    // ---------- Audio codec ----------
    if (audioCodec && audioFormat)
    {
        media_status_t cs = AMediaCodec_configure(audioCodec, audioFormat, NULL, NULL, 0);
        if (cs != AMEDIA_OK)
            LogInfo("[-] audio configure 失败: %d", cs);
        AMediaFormat_delete(audioFormat);
        audioFormat = nullptr;
    }

    if (videoCodec)
        AMediaCodec_start(videoCodec);
    if (audioCodec)
        AMediaCodec_start(audioCodec);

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
            gAudioThreadRunning = true;
        else
            delete a;
    }
    if (videoCodec)
    {
        if (pthread_create(&gVideoThread, nullptr, video_decode_thread_func, &gVideoFd) == 0)
            gVideoThreadRunning = true;
    }

    gPlayerInited = true;
    LogInfo("[播放器] 初始化完成: %s", video_path);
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
    LogInfo("[播放器] 已关闭");
}

// ============================================================
// 主渲染循环
// ============================================================
int main(int argc, char **argv)
{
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
        LogInfo("[-] ImGui initialization failed");
        return -1;
    }

    std::thread processInputEventThread([&]
                                        {
        while (state)
        {
            imgui.ProcessInputEvent();
            std::this_thread::sleep_for(std::chrono::microseconds(1));
        } });

    const char *videoPath = argv[1];
    InitVideoPlayer(videoPath);

    // ★ 进度条拖动状态
    static bool  dragging  = false;
    static float dragValue = 0.0f;

    while (state)
    {
        updateVideoTextureForImGui();
        imgui.BeginFrame();

        if (showDemoWindow)
            ImGui::ShowDemoWindow(&showDemoWindow);

        {
            ImGui::Begin(videoPath, &state);

            ImGui::Text("Video: %dx%d  Player: %s",
                        video_width, video_height,
                        gPlayerInited ? (gPaused ? "paused" : "running") : "stopped");

            if (gVideoTextureId != 0)
            {
                ImVec2 avail = ImGui::GetContentRegionAvail();
                avail.y = std::max(60.0f, avail.y - 90.0f);   // 给控制条留空间
                ImGui::Image((ImTextureID)(intptr_t)gVideoTextureId,
                             avail, ImVec2(0, 0), ImVec2(1, 1));
            }
            else
            {
                ImGui::TextDisabled("Loading video stream...");
            }

            ImGui::Separator();

            // ===== 进度条 + 时间 =====
            double curSec = (double)gCurrentPosUs.load() / 1e6;
            double durSec = (double)gDurationUs.load() / 1e6;
            if (durSec <= 0.0) durSec = 1.0;

            if (!dragging) dragValue = (float)curSec;

            ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - 140.0f);
            ImGui::SliderFloat("##seek", &dragValue, 0.0f, (float)durSec, "",
                               ImGuiSliderFlags_NoInput);

            if (ImGui::IsItemActivated()) dragging = true;
            if (ImGui::IsItemDeactivatedAfterEdit())
            {
                dragging = false;
                int64_t target = (int64_t)(dragValue * 1e6);
                gSeekVideoUs = target;
                gSeekAudioUs = target;
                gCurrentPosUs = target;
                LogInfo("[UI] seek -> %.2f s", dragValue);
            }

            ImGui::SameLine();
            ImGui::Text("%02d:%02d / %02d:%02d",
                        (int)(curSec / 60), (int)((int64_t)curSec % 60),
                        (int)(durSec / 60), (int)((int64_t)durSec % 60));

            // ===== 暂停 / 停止 按钮 =====
            if (ImGui::Button(gPaused ? "Play" : "Pause", ImVec2(80, 0)))
            {
                gPaused = !gPaused;
                LogInfo("[UI] %s", gPaused ? "Pause" : "Play");
            }

            ImGui::SameLine();
            if (ImGui::Button("Stop", ImVec2(80, 0)))
            {
                gPaused = true;
                gSeekVideoUs = 0;
                gSeekAudioUs = 0;
                gCurrentPosUs = 0;
                dragValue = 0.0f;
                LogInfo("[UI] Stop -> 0");
            }

            ImGui::End();
        }

        if (showAnotherWindow)
        {
            ImGui::Begin("Another Window", &showAnotherWindow);
            ImGui::Text("Hello from another window!");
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