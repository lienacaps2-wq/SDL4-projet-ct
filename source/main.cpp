#include "whb/sdcard.h"
#include "coreinit/thread.h"
#include "coreinit/cache.h"
#include "vpad/input.h"
#include "SDL2/SDL.h"
#include "atomic"
#include "cmath"
#include "cstdio"
#include "cstring"
#include "deque"
#include "string"
#include "browser.hpp"

extern "C" {
#include "libavformat/avformat.h"
#include "libavcodec/avcodec.h"
#include "libswresample/swresample.h"
}

struct PlayerState {
    AVFormatContext *fmtCtx = nullptr;
    AVCodecContext *vidCtx = nullptr;
    AVCodecContext *audCtx = nullptr;
    SwrContext *swrCtx = nullptr;
    SDL_AudioDeviceID audioDev = 0;

    int videoStreamIdx = -1;
    int audioStreamIdx = -1;

    SDL_mutex *queueMutex = nullptr;
    std::deque<AVPacket *> videoPktQueue;

    std::atomic_bool running{true};
    std::atomic_bool paused{false};
    std::atomic_bool bufferReady{false};
    std::atomic_bool audioStarted{false};

    std::atomic_bool seekRequested{false};
    int64_t seekTargetPts = 0;
    double seekTargetSec = 0.0;

    uint64_t totalAudioBytesQueued = 0;
    double audioBaseSec = 0.0;
    uint32_t startTicks = 0;
};

static std::string formatTime(double seconds) {
    if (seconds < 0.0) seconds = 0.0;
    int totalSec = (int)seconds;
    int hrs = totalSec / 3600;
    int mins = (totalSec % 3600) / 60;
    int secs = totalSec % 60;
    std::string buf(32, '\0');
    if (hrs > 0) {
        std::snprintf(buf.data(), buf.size(), "%d:%02d:%02d", hrs, mins, secs);
    } else {
        std::snprintf(buf.data(), buf.size(), "%02d:%02d", mins, secs);
    }
    return std::string(buf.c_str());
}

static void drawStatusNow(SDL_Renderer *renderer, const std::string &line1, const std::string &line2 = "", bool isError = false) {
    if (isError) {
        SDL_SetRenderDrawColor(renderer, 150, 20, 20, 255);
    } else {
        SDL_SetRenderDrawColor(renderer, 15, 45, 95, 255);
    }
    SDL_RenderClear(renderer);
    drawBitmapText(renderer, 50, 300, 3, {235, 245, 255, 255}, line1);
    if (!line2.empty()) {
        drawBitmapText(renderer, 50, 355, 2, {190, 215, 240, 255}, line2);
    }
    SDL_RenderPresent(renderer);
}

static int avioInterruptCallback(void *opaque) {
    PlayerState *st = (PlayerState *)opaque;
    return st->running.load() ? 0 : 1;
}

static int ioAndAudioThread(void *userdata) {
    OSSetThreadAffinity(OSGetCurrentThread(), OS_THREAD_ATTRIB_AFFINITY_CPU2);

    PlayerState *st = (PlayerState *)userdata;
    AVPacket *pkt = av_packet_alloc();
    AVFrame *aFrame = av_frame_alloc();
    int maxBufSamples = 16384;
    uint8_t *audioOutBuf = nullptr;
    av_samples_alloc(&audioOutBuf, nullptr, 2, maxBufSamples, AV_SAMPLE_FMT_S16, 0);
    uint32_t bufferStartTicks = SDL_GetTicks();

    while (st->running.load()) {
        if (st->seekRequested.load()) {
            SDL_LockMutex(st->queueMutex);
            int64_t targetTs = st->seekTargetPts;
            double targetSec = st->seekTargetSec;

            while (!st->videoPktQueue.empty()) {
                AVPacket *p = st->videoPktQueue.front();
                st->videoPktQueue.pop_front();
                av_packet_free(&p);
            }
            st->totalAudioBytesQueued = 0;
            st->audioBaseSec = targetSec;
            SDL_UnlockMutex(st->queueMutex);

            av_seek_frame(st->fmtCtx, st->videoStreamIdx, targetTs, AVSEEK_FLAG_BACKWARD);

            if (st->audCtx) avcodec_flush_buffers(st->audCtx);
            if (st->audioDev > 0) SDL_ClearQueuedAudio(st->audioDev);

            bufferStartTicks = SDL_GetTicks();
            st->bufferReady.store(false);
            st->seekRequested.store(false);
            continue;
        }

        SDL_LockMutex(st->queueMutex);
        size_t vQueueLen = st->videoPktQueue.size();
        SDL_UnlockMutex(st->queueMutex);

        if (!st->bufferReady.load() && (vQueueLen >= 25 || (SDL_GetTicks() - bufferStartTicks) >= 1200)) {
            st->bufferReady.store(true);
        }

        bool audioFull = (st->audioDev > 0 && SDL_GetQueuedAudioSize(st->audioDev) > 48000 * 6);
        if (vQueueLen >= 240 && (st->audioDev == 0 || audioFull)) {
            SDL_Delay(1);
            continue;
        }

        if (av_read_frame(st->fmtCtx, pkt) < 0) {
            st->bufferReady.store(true);
            if (!st->audioStarted.load() && st->audioDev > 0 && !st->paused.load()) {
                SDL_PauseAudioDevice(st->audioDev, 0);
                st->audioStarted.store(true);
            }
            SDL_Delay(10);
            continue;
        }

        if (pkt->stream_index == st->audioStreamIdx && st->audCtx && st->audioDev > 0) {
            if (avcodec_send_packet(st->audCtx, pkt) == 0) {
                while (avcodec_receive_frame(st->audCtx, aFrame) == 0) {
                    if (!st->swrCtx && aFrame->sample_rate > 0 && aFrame->channels > 0) {
                        uint64_t inLayout = aFrame->channel_layout
                                                ? aFrame->channel_layout
                                                : av_get_default_channel_layout(aFrame->channels);
                        st->swrCtx = swr_alloc_set_opts(
                            nullptr,
                            AV_CH_LAYOUT_STEREO, AV_SAMPLE_FMT_S16, 48000,
                            inLayout, (AVSampleFormat)aFrame->format, aFrame->sample_rate,
                            0, nullptr
                        );
                        if (swr_init(st->swrCtx) < 0) {
                            swr_free(&st->swrCtx);
                        }
                    }

                    if (st->swrCtx) {
                        int outSamples = swr_convert(st->swrCtx, &audioOutBuf, maxBufSamples,
                                                     (const uint8_t **)aFrame->data, aFrame->nb_samples);
                        if (outSamples > 0) {
                            uint32_t bytes = outSamples * 2 * sizeof(int16_t);
                            SDL_QueueAudio(st->audioDev, audioOutBuf, bytes);

                            SDL_LockMutex(st->queueMutex);
                            st->totalAudioBytesQueued += bytes;
                            SDL_UnlockMutex(st->queueMutex);

                            if (!st->audioStarted.load() && st->bufferReady.load() && !st->paused.load() &&
                                SDL_GetQueuedAudioSize(st->audioDev) >= 48000 * 2) {
                                SDL_PauseAudioDevice(st->audioDev, 0);
                                st->audioStarted.store(true);
                            }
                        }
                    }
                }
            }
            av_packet_unref(pkt);
        } else if (pkt->stream_index == st->videoStreamIdx) {
            AVPacket *queuedPkt = av_packet_alloc();
            if (av_new_packet(queuedPkt, pkt->size) == 0) {
                std::memcpy(queuedPkt->data, pkt->data, pkt->size);
                queuedPkt->pts = pkt->pts;
                queuedPkt->dts = pkt->dts;
                queuedPkt->duration = pkt->duration;
                queuedPkt->flags = pkt->flags;
                queuedPkt->stream_index = pkt->stream_index;
                DCFlushRange(queuedPkt->data, queuedPkt->size + AV_INPUT_BUFFER_PADDING_SIZE);

                SDL_LockMutex(st->queueMutex);
                st->videoPktQueue.push_back(queuedPkt);
                SDL_UnlockMutex(st->queueMutex);
            } else {
                av_packet_free(&queuedPkt);
            }
            av_packet_unref(pkt);
        } else {
            av_packet_unref(pkt);
        }
    }

    av_freep(&audioOutBuf);
    av_frame_free(&aFrame);
    av_packet_free(&pkt);
    return 0;
}

static bool waitForErrorDismiss(SDL_Renderer *renderer, const std::string &errMsg) {
    VPADStatus vpad{};
    VPADReadError vpadErr = VPAD_READ_SUCCESS;
    while (true) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_QUIT) return false;
        }
        if (VPADRead(VPAD_CHAN_0, &vpad, 1, &vpadErr) > 0 && vpadErr == VPAD_READ_SUCCESS) {
            if (vpad.trigger & VPAD_BUTTON_B) return true;
        }
        drawStatusNow(renderer, errMsg, "PRESS B TO RETURN TO BROWSER", true);
        SDL_Delay(16);
    }
}

static void drawPlaybackHUD(SDL_Renderer *renderer, double currentSec, double durationSec, bool isPaused) {
    SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(renderer, 12, 16, 26, 210);
    SDL_Rect hudBg = {0, 590, 1280, 130};
    SDL_RenderFillRect(renderer, &hudBg);

    SDL_SetRenderDrawColor(renderer, 60, 70, 90, 255);
    SDL_Rect barBg = {40, 612, 1200, 16};
    SDL_RenderFillRect(renderer, &barBg);

    double ratio = (durationSec > 0.0) ? (currentSec / durationSec) : 0.0;
    if (ratio < 0.0) ratio = 0.0;
    if (ratio > 1.0) ratio = 1.0;

    SDL_SetRenderDrawColor(renderer, 65, 165, 255, 255);
    SDL_Rect barFill = {40, 612, (int)(1200.0 * ratio), 16};
    SDL_RenderFillRect(renderer, &barFill);

    std::string stateLabel = isPaused ? "[PAUSED] " : "[PLAYING] ";
    std::string timeText = stateLabel + formatTime(currentSec) + " / " + formatTime(durationSec);
    drawBitmapText(renderer, 40, 642, 2, {255, 255, 255, 255}, timeText);

    drawBitmapText(renderer, 40, 678, 2, {175, 210, 245, 255},
                   "A: PAUSE   LEFT/RIGHT: -/+10S   L/R: -/+30S   X: HUD   B: BROWSER");
}

static bool playVideoFile(SDL_Renderer *renderer, const std::string &videoPath) {
    PlayerState st;
    st.queueMutex = SDL_CreateMutex();

    st.fmtCtx = avformat_alloc_context();
    st.fmtCtx->interrupt_callback.callback = avioInterruptCallback;
    st.fmtCtx->interrupt_callback.opaque = &st;

    std::string fileUrl = "file:" + videoPath;
    drawStatusNow(renderer, "STEP 1: OPENING MP4...", videoPath);
    if (avformat_open_input(&st.fmtCtx, fileUrl.c_str(), nullptr, nullptr) < 0) {
        SDL_DestroyMutex(st.queueMutex);
return waitForErrorDismiss(renderer, "ERROR AT STEP 1: CANNOT OPEN FILE");
}
for (unsigned int i = 0; i < st.fmtCtx->nb_streams; i++) {
AVMediaType type = st.fmtCtx->streams[i]->codecpar->codec_type;
if (type == AVMEDIA_TYPE_VIDEO && st.videoStreamIdx == -1) st.videoStreamIdx = i;
if (type == AVMEDIA_TYPE_AUDIO && st.audioStreamIdx == -1) st.audioStreamIdx = i;
}
if (st.videoStreamIdx == -1) {
avformat_close_input(&st.fmtCtx);
SDL_DestroyMutex(st.queueMutex);
return waitForErrorDismiss(renderer, "ERROR: NO VIDEO STREAM FOUND");
}
AVCodecParameters *vPar = st.fmtCtx->streams[st.videoStreamIdx]->codecpar;
const AVCodec *vCodec = nullptr;
    if (vPar->codec_id == AV_CODEC_ID_H264 && (vPar->width % 128 == 0) && vPar->width <= 1920 && vPar->height <= 1088) {
        vCodec = avcodec_find_decoder_by_name("h264_wiiu");
    }
if (!vCodec) {
avformat_close_input(&st.fmtCtx);
SDL_DestroyMutex(st.queueMutex);
return waitForErrorDismiss(renderer, "ERROR: UNSUPPORTED VIDEO CODEC");
}
st.vidCtx = avcodec_alloc_context3(vCodec);
st.vidCtx->thread_count = 1;
avcodec_parameters_to_context(st.vidCtx, vPar);
if (st.vidCtx->extradata && st.vidCtx->extradata_size >= 4) {
uint8_t *ed = st.vidCtx->extradata;
if (*ed == 1) {
st.vidCtx->profile = *(ed + 1);
st.vidCtx->level = *(ed + 3);
}
DCFlushRange(st.vidCtx->extradata, st.vidCtx->extradata_size + AV_INPUT_BUFFER_PADDING_SIZE);
}
if (avcodec_open2(st.vidCtx, vCodec, nullptr) < 0) {
avcodec_free_context(&st.vidCtx);
avformat_close_input(&st.fmtCtx);
SDL_DestroyMutex(st.queueMutex);
return waitForErrorDismiss(renderer, "ERROR AT STEP 3: H264_WIIU OPEN FAILED");
}
std::string audName = "NONE";
if (st.audioStreamIdx != -1) {
AVCodecParameters *aPar = st.fmtCtx->streams[st.audioStreamIdx]->codecpar;
const AVCodec *aCodec = avcodec_find_decoder(aPar->codec_id);
if (aCodec) {
audName = aCodec->name;
st.audCtx = avcodec_alloc_context3(aCodec);
avcodec_parameters_to_context(st.audCtx, aPar);
if (avcodec_open2(st.audCtx, aCodec, nullptr) == 0) {
SDL_AudioSpec want{}, have{};
want.freq = 48000;
want.format = AUDIO_S16SYS;
want.channels = 2;
want.samples = 2048;
st.audioDev = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
} else {
audName = "OPEN_FAIL";
avcodec_free_context(&st.audCtx);
}
} else {
audName = "NO_DECODER(" + std::to_string((int)aPar->codec_id) + ")";
}
}
double durationSec = (st.fmtCtx->duration != AV_NOPTS_VALUE)
? (double)st.fmtCtx->duration / (double)AV_TIME_BASE
: 0.0;
AVRational vTimeBase = st.fmtCtx->streams[st.videoStreamIdx]->time_base;
SDL_Thread *ioThread = SDL_CreateThread(ioAndAudioThread, "IOAudioThread", &st);
AVFrame *vFrame = av_frame_alloc();
SDL_Texture *texA = nullptr;
SDL_Texture *texB = nullptr;
bool useTexB = false;
uint32_t texFormat = 0;
bool hasUploadedFrame = false;
double pendingPtsSec = 0.0;
double clockSec = 0.0;
double clockOffsetSec = 0.0;
bool clockSynced = false;
bool returnToBrowser = false;
uint32_t pauseStartTicks = 0;
uint32_t hudVisibleUntil = SDL_GetTicks() + 3500;
bool hudPinned = false;
int lastSendRet = 0;
int lastRecvRet = 0;
VPADStatus vpad{};
VPADReadError vpadErr = VPAD_READ_SUCCESS;
while (st.running.load()) {
SDL_Event event;
while (SDL_PollEvent(&event)) {
if (event.type == SDL_QUIT) {
st.running.store(false);
returnToBrowser = false;
}
}
double seekDelta = 0.0;
if (VPADRead(VPAD_CHAN_0, &vpad, 1, &vpadErr) > 0 && vpadErr == VPAD_READ_SUCCESS) {
uint32_t trig = vpad.trigger;
if (trig & VPAD_BUTTON_B) {
st.running.store(false);
returnToBrowser = true;
} else if (trig & VPAD_BUTTON_A) {
bool nowPaused = !st.paused.load();
st.paused.store(nowPaused);
hudVisibleUntil = SDL_GetTicks() + 3000;
if (nowPaused) {
pauseStartTicks = SDL_GetTicks();
if (st.audioDev > 0) SDL_PauseAudioDevice(st.audioDev, 1);
} else {
st.startTicks += (SDL_GetTicks() - pauseStartTicks);
if (st.audioDev > 0) SDL_PauseAudioDevice(st.audioDev, 0);
}
} else if ((trig & VPAD_BUTTON_X) || (vpad.tpNormal.touched && vpad.tpNormal.validity == VPAD_VALID)) {
hudPinned = !hudPinned;
hudVisibleUntil = SDL_GetTicks() + 3000;
} else if (trig & (VPAD_BUTTON_LEFT | VPAD_STICK_L_EMULATION_LEFT)) {
seekDelta = -10.0;
} else if (trig & (VPAD_BUTTON_RIGHT | VPAD_STICK_L_EMULATION_RIGHT)) {
seekDelta = 10.0;
} else if (trig & VPAD_BUTTON_L) {
seekDelta = -30.0;
} else if (trig & VPAD_BUTTON_R) {
seekDelta = 30.0;
}
}
if (!st.running.load()) break;
if (seekDelta != 0.0 && !st.seekRequested.load()) {
double target = clockSec + seekDelta;
if (target < 0.0) target = 0.0;
if (durationSec > 1.0 && target > durationSec - 1.0) target = durationSec - 1.0;
st.seekTargetSec = target;
st.seekTargetPts = av_rescale_q((int64_t)(target * AV_TIME_BASE), AV_TIME_BASE_Q, vTimeBase);
st.seekRequested.store(true);
avcodec_flush_buffers(st.vidCtx);
hasUploadedFrame = false;
clockSynced = false;
clockOffsetSec = target;
clockSec = target;
st.startTicks = SDL_GetTicks();
if (st.paused.load()) pauseStartTicks = st.startTicks;
hudVisibleUntil = SDL_GetTicks() + 3000;
}
if (!st.bufferReady.load() || st.seekRequested.load()) {
std::string info = "V:" + std::to_string(vPar->width) + "x" + std::to_string(vPar->height) +
" P=" + std::to_string(st.vidCtx->profile) +
" L=" + std::to_string(st.vidCtx->level) +
" A=" + audName;
drawStatusNow(renderer, "STEP 4: BUFFERING...  " + formatTime(clockSec), info);
st.startTicks = SDL_GetTicks();
if (st.paused.load()) pauseStartTicks = st.startTicks;
continue;
}
if (st.audioDev > 0 && !st.audioStarted.load() && !st.paused.load()) {
SDL_PauseAudioDevice(st.audioDev, 0);
st.audioStarted.store(true);
}
bool isPaused = st.paused.load();
bool showHud = hudPinned || isPaused || (SDL_GetTicks() < hudVisibleUntil);
if (isPaused) {
SDL_Texture *curTex = useTexB ? texA : texB;
if (curTex) {
SDL_RenderCopy(renderer, curTex, nullptr, nullptr);
} else {
SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
SDL_RenderClear(renderer);
}
if (showHud) drawPlaybackHUD(renderer, clockSec, durationSec, true);
SDL_RenderPresent(renderer);
continue;
}
double wallSec = (SDL_GetTicks() - st.startTicks) / 1000.0;
if (st.audioDev > 0 && st.audioStarted.load()) {
SDL_LockMutex(st.queueMutex);
uint64_t queuedTotal = st.totalAudioBytesQueued;
double baseSec = st.audioBaseSec;
SDL_UnlockMutex(st.queueMutex);
uint32_t queued = SDL_GetQueuedAudioSize(st.audioDev);
uint64_t played = (queuedTotal > queued) ? (queuedTotal - queued) : 0;
double audioSec = baseSec + ((double)played / (48000.0 * 4.0));
if (!clockSynced) {
clockOffsetSec = audioSec - wallSec;
clockSynced = true;
} else {
double drift = audioSec - (wallSec + clockOffsetSec);
if (std::fabs(drift) > 0.030) {
clockOffsetSec += drift * 0.25;
}
}
}
clockSec = wallSec + clockOffsetSec;
if (!hasUploadedFrame) {
AVPacket *pkt = nullptr;
SDL_LockMutex(st.queueMutex);
if (!st.videoPktQueue.empty()) {
pkt = st.videoPktQueue.front();
st.videoPktQueue.pop_front();
}
SDL_UnlockMutex(st.queueMutex);
if (pkt) {
lastSendRet = avcodec_send_packet(st.vidCtx, pkt);
if (lastSendRet == 0) {
lastRecvRet = avcodec_receive_frame(st.vidCtx, vFrame);
if (lastRecvRet == 0) {
pendingPtsSec = (vFrame->best_effort_timestamp != AV_NOPTS_VALUE)
? vFrame->best_effort_timestamp * av_q2d(vTimeBase)
: clockSec;
if (!texA) {
texFormat = (vFrame->format == AV_PIX_FMT_NV12)
? SDL_PIXELFORMAT_NV12
: SDL_PIXELFORMAT_IYUV;
texA = SDL_CreateTexture(renderer, texFormat,
SDL_TEXTUREACCESS_STREAMING,
vFrame->width, vFrame->height);
texB = SDL_CreateTexture(renderer, texFormat,
SDL_TEXTUREACCESS_STREAMING,
vFrame->width, vFrame->height);
}
SDL_Texture *targetTex = useTexB ? texB : texA;
if ((clockSec - pendingPtsSec) <= 0.090) {
                            if (texFormat == SDL_PIXELFORMAT_NV12) {
                                SDL_UpdateNVTexture(targetTex, nullptr, *vFrame->data, *vFrame->linesize, *(vFrame->data + 1), *(vFrame->linesize + 1));
                            } else {
                                SDL_UpdateYUVTexture(targetTex, nullptr, *vFrame->data, *vFrame->linesize, *(vFrame->data + 1), *(vFrame->linesize + 1), *(vFrame->data + 2), *(vFrame->linesize + 2));
                            }
hasUploadedFrame = true;
}
av_frame_unref(vFrame);
}
}
av_packet_free(&pkt);
// If decoder hasn't produced a frame yet, display exact send/recv error codes!
if (!texA && !hasUploadedFrame) {
drawStatusNow(renderer,
"DECODING... SEND=" + std::to_string(lastSendRet) + " RECV=" + std::to_string(lastRecvRet),
"V:" + std::to_string(vPar->width) + "x" + std::to_string(vPar->height) + " A:" + audName);
}
}
}
if (hasUploadedFrame && clockSec >= (pendingPtsSec - 0.012)) {
SDL_Texture *targetTex = useTexB ? texB : texA;
SDL_RenderCopy(renderer, targetTex, nullptr, nullptr);
if (showHud) drawPlaybackHUD(renderer, clockSec, durationSec, false);
SDL_RenderPresent(renderer);
useTexB = !useTexB;
hasUploadedFrame = false;
}
}
st.running.store(false);
if (st.audioDev > 0) {
SDL_PauseAudioDevice(st.audioDev, 1);
SDL_ClearQueuedAudio(st.audioDev);
}
if (returnToBrowser) {
if (ioThread) SDL_WaitThread(ioThread, nullptr);
SDL_LockMutex(st.queueMutex);
while (!st.videoPktQueue.empty()) {
AVPacket *p = st.videoPktQueue.front();
st.videoPktQueue.pop_front();
av_packet_free(&p);
}
SDL_UnlockMutex(st.queueMutex);
if (st.audioDev > 0) SDL_CloseAudioDevice(st.audioDev);
if (vFrame) av_frame_free(&vFrame);
if (texA) SDL_DestroyTexture(texA);
if (texB) SDL_DestroyTexture(texB);
if (st.queueMutex) SDL_DestroyMutex(st.queueMutex);
if (st.swrCtx) swr_free(&st.swrCtx);
if (st.audCtx) avcodec_free_context(&st.audCtx);
if (st.vidCtx) avcodec_free_context(&st.vidCtx);
if (st.fmtCtx) avformat_close_input(&st.fmtCtx);
} else {
if (ioThread) SDL_DetachThread(ioThread);
}
return returnToBrowser;
}
int main(int argc, char **argv) {
if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO) < 0) return -1;
SDL_Window *window = SDL_CreateWindow("Wii U MP4 Player",
SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
1280, 720, SDL_WINDOW_SHOWN);
SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "1");
    SDL_Renderer *renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_ACCELERATED);
if (!WHBMountSdCard()) {
SDL_Quit();
return -1;
}
std::string sdRoot = WHBGetSdCardMountPath();
while (true) {
std::string selectedFile = runFileBrowser(renderer, sdRoot);
if (selectedFile.empty()) break;
bool backToBrowser = playVideoFile(renderer, selectedFile);
if (!backToBrowser) break;
}
WHBUnmountSdCard();
return 0;
}
