#pragma once
// Native SDL2 48kHz Stereo Real-Time Audio Mixer:
// - Background music (WAV / MP3 via libmpg123 / OGG via libvorbisfile) with shuffle & smooth ducking
// - VocalLocal clip sequencer (vocallocal_fr / vocallocal) using vocallocal_data.json
// - Async /api/tts WAV fetcher & narration player
// - Severe alert tones (beep.wav + severe voice) & 1000Hz -18dBFS SMPTE standby test tone

#include "config.hpp"
#include "json.hpp"
#include "weather_service.hpp"

#include <SDL2/SDL.h>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

struct PcmBuffer {
    std::vector<float> samples; // interleaved stereo @ 48000 Hz
    size_t frames() const { return samples.size() / 2; }
    int durationMs() const { return static_cast<int>((frames() * 1000ULL) / 48000ULL); }
};

class AudioEngine {
public:
    static constexpr int SAMPLE_RATE = 48000;

    explicit AudioEngine(AppConfig& cfg);
    ~AudioEngine();

    bool init(bool enableAudioDevice = true, int udpPcmPort = 0);
    bool loadVocalData(const std::string& dataDir);
    void shutdown();

    void startMusic();
    void stopMusic();
    void stopVoice();
    void stopAll();

    void startTestTone(); // 1000 Hz @ -18 dBFS (0.125)
    void stopTestTone();  // 150 ms linear fade out

    // VocalLocal & TTS narration entry points
    void playCC(int temp, const std::string& condNarration);
    void playLF(const LocalForecastPeriod& period, int slideDelayMs);
    void playEF();
    void playRadar();
    void playSevere(const std::string& alertName);
    void playBulletinTTS(const WeatherAlert& alert, const std::string& introNarrationCode,
                         bool includeIntro, std::function<void(int totalMs)> onDurationReady = nullptr);

    void enqueueVoiceClips(const std::vector<std::string>& filePaths);

    // Pure CPU audio decoders -> 48kHz stereo float PCM
    static bool decodeWavMemory(const uint8_t* data, size_t len, PcmBuffer& out);
    static bool decodeFile(const std::string& absPath, PcmBuffer& out);

private:
    struct VocalEntry {
        std::string name;
        int durationMs = 1500;
    };

    static void sdlAudioCallback(void* userdata, Uint8* stream, int len);
    void mixAudio(float* outStereo, int numFrames);
    void discoverMusicTracks();
    void musicLoaderLoop();
    void voiceLoaderLoop();
    void udpAudioPumpLoop();
    void pruneFinishedTtsLocked();

    AppConfig& cfg_;
    SDL_AudioDeviceID devId_ = 0;
    int udpPort_ = 0;
    int udpSock_ = -1;
    std::thread udpPumpThread_;
    bool audioEnabled_ = false;
    std::atomic<bool> alive_{false};

    // Music playlist & double-buffered PCM playback
    std::mutex musicMu_;
    std::vector<std::string> musicTracks_;
    size_t musicTrackIdx_ = 0;
    bool musicPlaying_ = false;
    PcmBuffer curMusic_;
    size_t curMusicFrame_ = 0;
    PcmBuffer nextMusic_;
    bool nextMusicReady_ = false;
    std::atomic<bool> needNextTrack_{false};
    std::thread musicLoaderThread_;

    // Voice queue
    std::mutex voiceMu_;
    std::deque<PcmBuffer> voiceQueue_;
    size_t curVoiceFrame_ = 0;
    int voiceGapSamples_ = 0;
    float currentDuckGain_ = 0.8f;

    // 1000 Hz SMPTE test tone
    std::atomic<bool> toneActive_{false};
    std::atomic<bool> toneFadingOut_{false};
    double tonePhase_ = 0.0;
    float toneGain_ = 0.0f;

    // VocalLocal lookup tables
    std::unordered_map<std::string, VocalEntry> longform_;
    std::unordered_map<std::string, VocalEntry> highlow_;
    std::unordered_map<std::string, VocalEntry> precip_;
    std::unordered_map<int, VocalEntry> shortcastByCode_;

    // Async voice clip loader (keeps disk I/O + WAV decode completely off the GL render thread)
    struct VoiceClipJob {
        uint64_t gen = 0;
        std::vector<std::string> filePaths;
    };
    std::atomic<uint64_t> voiceGen_{0};
    std::mutex voiceJobMu_;
    std::condition_variable voiceJobCv_;
    bool hasVoiceJob_ = false;
    VoiceClipJob pendingVoiceJob_;
    std::thread voiceLoaderThread_;

    // Async TTS worker threads (pruned on completion to prevent thread stack leaks)
    struct TrackedThread {
        std::shared_ptr<std::atomic<bool>> done;
        std::thread thread;
    };
    std::mutex ttsThreadMu_;
    std::vector<TrackedThread> ttsThreads_;
};
