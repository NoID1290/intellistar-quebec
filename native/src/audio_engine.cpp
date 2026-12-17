#include "audio_engine.hpp"
#include "http_client.hpp"
#include "text_renderer.hpp"

#include <mpg123.h>
#include <vorbis/vorbisfile.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <regex>

namespace {

constexpr double kPi = 3.14159265358979323846;

bool endsWithCI(const std::string& s, const std::string& suf) {
    if (s.size() < suf.size()) return false;
    size_t off = s.size() - suf.size();
    for (size_t i = 0; i < suf.size(); ++i) {
        char a = s[off + i], b = suf[i];
        if (a >= 'A' && a <= 'Z') a += 32;
        if (b >= 'A' && b <= 'Z') b += 32;
        if (a != b) return false;
    }
    return true;
}

void resampleTo48kStereo(const float* src, size_t srcFrames, int srcChannels, int srcRate, PcmBuffer& out) {
    out.samples.clear();
    if (!src || srcFrames == 0 || srcChannels <= 0 || srcRate <= 0) return;

    if (srcRate == AudioEngine::SAMPLE_RATE) {
        out.samples.resize(srcFrames * 2);
        for (size_t i = 0; i < srcFrames; ++i) {
            float l = src[i * srcChannels];
            float r = (srcChannels >= 2) ? src[i * srcChannels + 1] : l;
            out.samples[i * 2 + 0] = l;
            out.samples[i * 2 + 1] = r;
        }
        return;
    }

    double ratio = static_cast<double>(srcRate) / static_cast<double>(AudioEngine::SAMPLE_RATE);
    size_t dstFrames = static_cast<size_t>(std::ceil(srcFrames / ratio));
    out.samples.resize(dstFrames * 2);
    for (size_t i = 0; i < dstFrames; ++i) {
        double srcPos = i * ratio;
        size_t i0 = static_cast<size_t>(srcPos);
        size_t i1 = std::min(i0 + 1, srcFrames - 1);
        float frac = static_cast<float>(srcPos - i0);
        float l0 = src[i0 * srcChannels];
        float l1 = src[i1 * srcChannels];
        float r0 = (srcChannels >= 2) ? src[i0 * srcChannels + 1] : l0;
        float r1 = (srcChannels >= 2) ? src[i1 * srcChannels + 1] : l1;
        out.samples[i * 2 + 0] = l0 + (l1 - l0) * frac;
        out.samples[i * 2 + 1] = r0 + (r1 - r0) * frac;
    }
}

uint16_t rd16(const uint8_t* p) { return uint16_t(p[0]) | (uint16_t(p[1]) << 8); }
uint32_t rd32(const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

bool decodeMp3File(const std::string& absPath, PcmBuffer& out) {
    int err = 0;
    mpg123_handle* mh = mpg123_new(nullptr, &err);
    if (!mh) return false;
    mpg123_param(mh, MPG123_ADD_FLAGS, MPG123_FORCE_FLOAT, 0.0);
    if (mpg123_open(mh, absPath.c_str()) != MPG123_OK) {
        mpg123_delete(mh);
        return false;
    }
    long rate = 44100;
    int channels = 2, encoding = 0;
    mpg123_getformat(mh, &rate, &channels, &encoding);
    mpg123_format_none(mh);
    mpg123_format(mh, rate, channels, MPG123_ENC_FLOAT_32);

    std::vector<float> raw;
    float buf[8192];
    size_t done = 0;
    while (true) {
        int rc = mpg123_read(mh, reinterpret_cast<unsigned char*>(buf), sizeof(buf), &done);
        if (done > 0) {
            size_t count = done / sizeof(float);
            raw.insert(raw.end(), buf, buf + count);
        }
        if (rc == MPG123_DONE || (rc != MPG123_OK && rc != MPG123_NEW_FORMAT)) break;
    }
    mpg123_close(mh);
    mpg123_delete(mh);

    if (raw.empty() || channels <= 0) return false;
    resampleTo48kStereo(raw.data(), raw.size() / channels, channels, static_cast<int>(rate), out);
    return !out.samples.empty();
}

bool decodeOggFile(const std::string& absPath, PcmBuffer& out) {
    OggVorbis_File vf;
    if (ov_fopen(absPath.c_str(), &vf) != 0) return false;
    vorbis_info* vi = ov_info(&vf, -1);
    if (!vi || vi->channels <= 0) { ov_clear(&vf); return false; }
    int channels = vi->channels;
    int rate = static_cast<int>(vi->rate);

    std::vector<float> raw;
    int section = 0;
    float** pcm = nullptr;
    while (true) {
        long n = ov_read_float(&vf, &pcm, 4096, &section);
        if (n <= 0) break;
        size_t base = raw.size();
        raw.resize(base + static_cast<size_t>(n) * channels);
        for (long i = 0; i < n; ++i) {
            for (int c = 0; c < channels; ++c) {
                raw[base + i * channels + c] = pcm[c][i];
            }
        }
    }
    ov_clear(&vf);
    if (raw.empty()) return false;
    resampleTo48kStereo(raw.data(), raw.size() / channels, channels, rate, out);
    return !out.samples.empty();
}

} // namespace

AudioEngine::AudioEngine(AppConfig& cfg) : cfg_(cfg) {
    currentDuckGain_ = cfg_.audio.musicVolume;
}

AudioEngine::~AudioEngine() {
    shutdown();
}

bool AudioEngine::decodeWavMemory(const uint8_t* data, size_t len, PcmBuffer& out) {
    out.samples.clear();
    if (!data || len < 44) return false;
    if (std::memcmp(data, "RIFF", 4) != 0 || std::memcmp(data + 8, "WAVE", 4) != 0) return false;

    uint16_t audioFmt = 0, channels = 0, bitsPerSample = 0;
    uint32_t sampleRate = 0;
    const uint8_t* pcmData = nullptr;
    uint32_t pcmSize = 0;

    size_t pos = 12;
    while (pos + 8 <= len) {
        const uint8_t* ch = data + pos;
        uint32_t csize = rd32(ch + 4);
        pos += 8;
        if (pos + csize > len) csize = static_cast<uint32_t>(len - pos);

        if (std::memcmp(ch, "fmt ", 4) == 0 && csize >= 16) {
            audioFmt = rd16(data + pos + 0);
            channels = rd16(data + pos + 2);
            sampleRate = rd32(data + pos + 4);
            bitsPerSample = rd16(data + pos + 14);
        } else if (std::memcmp(ch, "data", 4) == 0) {
            pcmData = data + pos;
            pcmSize = csize;
            break;
        }
        pos += csize + (csize & 1u);
    }

    if (!pcmData || pcmSize == 0 || channels == 0 || sampleRate == 0) return false;

    std::vector<float> tmp;
    if (audioFmt == 1 && bitsPerSample == 16) {
        size_t totalSamples = pcmSize / 2;
        tmp.resize(totalSamples);
        const int16_t* s16 = reinterpret_cast<const int16_t*>(pcmData);
        for (size_t i = 0; i < totalSamples; ++i) tmp[i] = s16[i] / 32768.0f;
    } else if (audioFmt == 1 && bitsPerSample == 8) {
        tmp.resize(pcmSize);
        for (size_t i = 0; i < pcmSize; ++i) tmp[i] = (int(pcmData[i]) - 128) / 128.0f;
    } else if (audioFmt == 1 && bitsPerSample == 24) {
        size_t totalSamples = pcmSize / 3;
        tmp.resize(totalSamples);
        for (size_t i = 0; i < totalSamples; ++i) {
            int32_t v = (pcmData[i*3] << 8) | (pcmData[i*3+1] << 16) | (pcmData[i*3+2] << 24);
            tmp[i] = (v >> 8) / 8388608.0f;
        }
    } else if (audioFmt == 3 && bitsPerSample == 32) {
        size_t totalSamples = pcmSize / 4;
        tmp.resize(totalSamples);
        std::memcpy(tmp.data(), pcmData, totalSamples * sizeof(float));
    } else {
        return false;
    }

    resampleTo48kStereo(tmp.data(), tmp.size() / channels, channels, static_cast<int>(sampleRate), out);
    return !out.samples.empty();
}

bool AudioEngine::decodeFile(const std::string& absPath, PcmBuffer& out) {
    if (!std::filesystem::exists(absPath)) return false;
    if (endsWithCI(absPath, ".mp3")) return decodeMp3File(absPath, out);
    if (endsWithCI(absPath, ".ogg") || endsWithCI(absPath, ".oga")) return decodeOggFile(absPath, out);

    // Default: try WAV (and if not WAV header, fallback to mp3)
    std::ifstream ifs(absPath, std::ios::binary | std::ios::ate);
    if (!ifs) return false;
    auto sz = ifs.tellg();
    if (sz <= 16) return false;
    ifs.seekg(0);
    std::vector<uint8_t> raw(static_cast<size_t>(sz));
    ifs.read(reinterpret_cast<char*>(raw.data()), sz);
    if (decodeWavMemory(raw.data(), raw.size(), out)) return true;
    return decodeMp3File(absPath, out);
}

bool AudioEngine::init(bool enableAudioDevice, int udpPcmPort) {
    mpg123_init();
    alive_ = true;
    udpPort_ = udpPcmPort;
    audioEnabled_ = enableAudioDevice || (udpPcmPort > 0);

    if (udpPcmPort > 0) {
        udpSock_ = ::socket(AF_INET, SOCK_DGRAM, 0);
        if (udpSock_ >= 0) {
            int sndBuf = 524288;
            ::setsockopt(udpSock_, SOL_SOCKET, SO_SNDBUF, &sndBuf, sizeof(sndBuf));
            std::fprintf(stderr, "[AudioEngine] Streaming 48kHz 16-bit stereo PCM over UDP to 127.0.0.1:%d (for ndi-bridge)\n", udpPcmPort);
            udpPumpThread_ = std::thread(&AudioEngine::udpAudioPumpLoop, this);
        }
    } else if (enableAudioDevice) {
        SDL_AudioSpec want{}, have{};
        want.freq = SAMPLE_RATE;
        want.format = AUDIO_F32SYS;
        want.channels = 2;
        want.samples = 1024;
        want.callback = &AudioEngine::sdlAudioCallback;
        want.userdata = this;

        devId_ = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
        if (devId_ == 0) {
            std::fprintf(stderr, "[AudioEngine] Warning: SDL_OpenAudioDevice failed (%s); continuing silent.\n", SDL_GetError());
            audioEnabled_ = false;
        } else {
            SDL_PauseAudioDevice(devId_, 0);
            std::fprintf(stderr, "[AudioEngine] SDL2 audio online: %d Hz, %d ch float32\n", have.freq, have.channels);
        }
    }

    discoverMusicTracks();
    musicLoaderThread_ = std::thread(&AudioEngine::musicLoaderLoop, this);
    voiceLoaderThread_ = std::thread(&AudioEngine::voiceLoaderLoop, this);
    return true;
}

void AudioEngine::udpAudioPumpLoop() {
    sockaddr_in dest{};
    dest.sin_family = AF_INET;
    dest.sin_port = htons(static_cast<uint16_t>(udpPort_));
    dest.sin_addr.s_addr = inet_addr("127.0.0.1");

    // 20 ms chunks = 960 stereo frames = 3840 bytes (fits cleanly in a single UDP datagram!)
    constexpr int kChunkFrames = 960;
    std::vector<float> fbuf(kChunkFrames * 2);
    std::vector<int16_t> s16buf(kChunkFrames * 2);

    auto nextWake = std::chrono::steady_clock::now();
    while (alive_) {
        nextWake += std::chrono::milliseconds(20);
        mixAudio(fbuf.data(), kChunkFrames);
        for (size_t i = 0; i < fbuf.size(); ++i) {
            float v = std::clamp(fbuf[i], -1.0f, 1.0f);
            s16buf[i] = static_cast<int16_t>(std::lrintf(v * 32767.0f));
        }
        if (udpSock_ >= 0) {
            ::sendto(udpSock_, s16buf.data(), s16buf.size() * sizeof(int16_t), 0,
                     reinterpret_cast<sockaddr*>(&dest), sizeof(dest));
        }
        auto now = std::chrono::steady_clock::now();
        if (now < nextWake) {
            std::this_thread::sleep_until(nextWake);
        } else if (now - nextWake > std::chrono::milliseconds(200)) {
            // Resync cleanly after OS suspend/stall so we never burst-flood UDP packets
            nextWake = now;
        }
    }
}

bool AudioEngine::loadVocalData(const std::string& dataDir) {
    json::Value doc = json::parseFile(dataDir + "/vocallocal_data.json");
    if (!doc.isObject()) return false;

    auto loadDict = [](const json::Value& obj, std::unordered_map<std::string, VocalEntry>& dst) {
        if (!obj.isObject()) return;
        for (const auto& [k, v] : obj.obj) {
            VocalEntry e;
            e.name = v.get("name").asString();
            e.durationMs = v.get("duration").asInt(1500);
            if (!e.name.empty()) dst[k] = std::move(e);
        }
    };
    loadDict(doc.get("longform"), longform_);
    loadDict(doc.get("highlow"), highlow_);
    loadDict(doc.get("precip"), precip_);

    if (doc.get("shortcast").isObject()) {
        for (const auto& [k, v] : doc.get("shortcast").obj) {
            VocalEntry e;
            e.name = v.get("name").asString();
            e.durationMs = v.get("duration").asInt(2000);
            int code = std::atoi(e.name.c_str());
            if (code > 0) shortcastByCode_[code] = std::move(e);
        }
    }
    std::fprintf(stderr, "[AudioEngine] Loaded VocalLocal data: %zu longform, %zu highlow, %zu precip, %zu shortcast\n",
                 longform_.size(), highlow_.size(), precip_.size(), shortcastByCode_.size());
    return true;
}

void AudioEngine::shutdown() {
    if (!alive_.exchange(false)) return;
    voiceGen_.fetch_add(1, std::memory_order_acq_rel);
    voiceJobCv_.notify_all();
    if (devId_) {
        SDL_PauseAudioDevice(devId_, 1);
        SDL_CloseAudioDevice(devId_);
        devId_ = 0;
    }
    if (udpPumpThread_.joinable()) udpPumpThread_.join();
    if (udpSock_ >= 0) { ::close(udpSock_); udpSock_ = -1; }
    if (musicLoaderThread_.joinable()) musicLoaderThread_.join();
    if (voiceLoaderThread_.joinable()) voiceLoaderThread_.join();
    {
        std::lock_guard<std::mutex> lk(ttsThreadMu_);
        for (auto& item : ttsThreads_) if (item.thread.joinable()) item.thread.join();
        ttsThreads_.clear();
    }
    mpg123_exit();
}

void AudioEngine::pruneFinishedTtsLocked() {
    auto it = ttsThreads_.begin();
    while (it != ttsThreads_.end()) {
        if (it->done && it->done->load(std::memory_order_acquire)) {
            if (it->thread.joinable()) it->thread.join();
            it = ttsThreads_.erase(it);
        } else {
            ++it;
        }
    }
}

void AudioEngine::voiceLoaderLoop() {
    while (alive_) {
        VoiceClipJob job;
        {
            std::unique_lock<std::mutex> lk(voiceJobMu_);
            voiceJobCv_.wait(lk, [this]() { return !alive_ || hasVoiceJob_; });
            if (!alive_) break;
            job = std::move(pendingVoiceJob_);
            hasVoiceJob_ = false;
        }

        if (job.gen != voiceGen_.load(std::memory_order_acquire)) continue;

        std::vector<PcmBuffer> decoded;
        decoded.reserve(job.filePaths.size());
        for (const auto& p : job.filePaths) {
            if (!alive_ || job.gen != voiceGen_.load(std::memory_order_acquire)) break;
            PcmBuffer buf;
            if (decodeFile(p, buf)) decoded.push_back(std::move(buf));
        }

        if (!alive_ || decoded.empty() || job.gen != voiceGen_.load(std::memory_order_acquire)) continue;
        std::lock_guard<std::mutex> lk(voiceMu_);
        if (job.gen != voiceGen_.load(std::memory_order_acquire)) continue;
        voiceQueue_.clear();
        curVoiceFrame_ = 0;
        voiceGapSamples_ = 0;
        for (auto& b : decoded) voiceQueue_.push_back(std::move(b));
    }
}

void AudioEngine::discoverMusicTracks() {
    std::vector<std::string> found;

    // 1. Try /api/music first (exact same precedence as webroot/js/audio.js)
    if (!cfg_.apiBaseUrl.empty()) {
        long status = 0;
        json::Value doc = HttpClient::getJson(cfg_.apiBaseUrl + "/api/music", 1500, &status);
        if (status >= 200 && status < 300 && doc.isObject() && doc.get("tracks").isArray()) {
            for (const auto& t : doc.get("tracks").arr) {
                if (t.isString() && !t.str.empty()) {
                    found.push_back(cfg_.webrootDir + "/" + t.str);
                }
            }
        }
    }

    // 2. Local filesystem scan fallback: webroot/music/custom -> webroot/music
    auto scanDir = [](const std::string& dir, std::vector<std::string>& dst) {
        if (!std::filesystem::exists(dir)) return;
        for (const auto& ent : std::filesystem::directory_iterator(dir)) {
            if (!ent.is_regular_file()) continue;
            std::string p = ent.path().string();
            if (endsWithCI(p, ".wav") || endsWithCI(p, ".mp3") || endsWithCI(p, ".ogg") || endsWithCI(p, ".oga")) {
                dst.push_back(p);
            }
        }
        std::sort(dst.begin(), dst.end());
    };

    if (found.empty()) scanDir(cfg_.webrootDir + "/music/custom", found);
    if (found.empty()) scanDir(cfg_.webrootDir + "/music", found);

    if (cfg_.audio.shuffle && found.size() > 1) {
        std::mt19937 rng(std::random_device{}());
        std::shuffle(found.begin(), found.end(), rng);
    } else if (cfg_.audio.randomStart && found.size() > 1) {
        size_t rot = std::random_device{}() % found.size();
        std::rotate(found.begin(), found.begin() + rot, found.end());
    }

    std::lock_guard<std::mutex> lk(musicMu_);
    musicTracks_ = std::move(found);
    musicTrackIdx_ = 0;
    std::fprintf(stderr, "[AudioEngine] Discovered %zu music tracks\n", musicTracks_.size());
}

void AudioEngine::musicLoaderLoop() {
    while (alive_) {
        if (needNextTrack_.exchange(false)) {
            std::string path;
            {
                std::lock_guard<std::mutex> lk(musicMu_);
                if (!musicTracks_.empty()) {
                    if (musicTrackIdx_ >= musicTracks_.size()) {
                        musicTrackIdx_ = 0;
                        if (cfg_.audio.shuffle && musicTracks_.size() > 1) {
                            std::mt19937 rng(std::random_device{}());
                            std::shuffle(musicTracks_.begin(), musicTracks_.end(), rng);
                        }
                    }
                    path = musicTracks_[musicTrackIdx_++];
                }
            }
            if (!path.empty()) {
                PcmBuffer decoded;
                if (decodeFile(path, decoded)) {
                    std::lock_guard<std::mutex> lk(musicMu_);
                    if (curMusic_.samples.empty()) {
                        curMusic_ = std::move(decoded);
                        curMusicFrame_ = static_cast<size_t>(std::max(0.0f, cfg_.audio.offsetSec) * SAMPLE_RATE);
                        if (curMusicFrame_ >= curMusic_.frames()) curMusicFrame_ = 0;
                        needNextTrack_ = true; // also preload the next track
                    } else {
                        nextMusic_ = std::move(decoded);
                        nextMusicReady_ = true;
                    }
                }
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

void AudioEngine::startMusic() {
    if (!cfg_.audio.enableMusic) return;
    std::lock_guard<std::mutex> lk(musicMu_);
    musicPlaying_ = true;
    if (curMusic_.samples.empty() || !nextMusicReady_) {
        needNextTrack_ = true;
    }
}

void AudioEngine::stopMusic() {
    std::lock_guard<std::mutex> lk(musicMu_);
    musicPlaying_ = false;
}

void AudioEngine::stopVoice() {
    voiceGen_.fetch_add(1, std::memory_order_acq_rel);
    {
        std::lock_guard<std::mutex> jlk(voiceJobMu_);
        hasVoiceJob_ = false;
    }
    std::lock_guard<std::mutex> lk(voiceMu_);
    voiceQueue_.clear();
    curVoiceFrame_ = 0;
    voiceGapSamples_ = 0;
}

void AudioEngine::stopAll() {
    stopMusic();
    stopVoice();
    stopTestTone();
}

void AudioEngine::startTestTone() {
    toneFadingOut_ = false;
    toneActive_ = true;
    toneGain_ = 0.125f; // -18 dBFS
}

void AudioEngine::stopTestTone() {
    if (toneActive_) toneFadingOut_ = true;
}

void AudioEngine::sdlAudioCallback(void* userdata, Uint8* stream, int len) {
    auto* self = static_cast<AudioEngine*>(userdata);
    int numFrames = len / (2 * static_cast<int>(sizeof(float)));
    self->mixAudio(reinterpret_cast<float*>(stream), numFrames);
}

void AudioEngine::mixAudio(float* outStereo, int numFrames) {
    std::memset(outStereo, 0, static_cast<size_t>(numFrames) * 2 * sizeof(float));

    // 1. Voice channel
    bool voiceActive = false;
    {
        std::lock_guard<std::mutex> lk(voiceMu_);
        float vVol = std::clamp(cfg_.audio.vocalVolume, 0.0f, 2.0f);
        int i = 0;
        while (i < numFrames && !voiceQueue_.empty()) {
            voiceActive = true;
            if (voiceGapSamples_ > 0) {
                int step = std::min(numFrames - i, voiceGapSamples_);
                voiceGapSamples_ -= step;
                i += step;
                continue;
            }
            const auto& front = voiceQueue_.front();
            size_t totalF = front.frames();
            size_t avail = (curVoiceFrame_ < totalF) ? (totalF - curVoiceFrame_) : 0;
            int toCopy = static_cast<int>(std::min<size_t>(numFrames - i, avail));
            for (int k = 0; k < toCopy; ++k) {
                outStereo[(i + k) * 2 + 0] += front.samples[(curVoiceFrame_ + k) * 2 + 0] * vVol;
                outStereo[(i + k) * 2 + 1] += front.samples[(curVoiceFrame_ + k) * 2 + 1] * vVol;
            }
            curVoiceFrame_ += toCopy;
            i += toCopy;
            if (curVoiceFrame_ >= totalF) {
                voiceQueue_.pop_front();
                curVoiceFrame_ = 0;
                voiceGapSamples_ = (SAMPLE_RATE * 50) / 1000; // exact 50 ms gap between clips
            }
        }
    }

    // 2. Background music with smooth 80 ms ducking ramp
    float targetGain = voiceActive ? std::clamp(cfg_.audio.musicDuckedVolume, 0.0f, 2.0f)
                                   : std::clamp(cfg_.audio.musicVolume, 0.0f, 2.0f);
    const float rampPerFrame = 1.0f / (0.08f * SAMPLE_RATE);

    {
        std::lock_guard<std::mutex> lk(musicMu_);
        if (musicPlaying_ && cfg_.audio.enableMusic) {
            int i = 0;
            while (i < numFrames) {
                if (curMusicFrame_ >= curMusic_.frames()) {
                    if (nextMusicReady_) {
                        curMusic_ = std::move(nextMusic_);
                        nextMusicReady_ = false;
                        curMusicFrame_ = static_cast<size_t>(std::max(0.0f, cfg_.audio.offsetSec) * SAMPLE_RATE);
                        if (curMusicFrame_ >= curMusic_.frames()) curMusicFrame_ = 0;
                        needNextTrack_ = true;
                    } else {
                        needNextTrack_ = true;
                        break;
                    }
                }
                size_t avail = curMusic_.frames() - curMusicFrame_;
                int toMix = static_cast<int>(std::min<size_t>(numFrames - i, avail));
                for (int k = 0; k < toMix; ++k) {
                    if (currentDuckGain_ < targetGain) currentDuckGain_ = std::min(targetGain, currentDuckGain_ + rampPerFrame);
                    else if (currentDuckGain_ > targetGain) currentDuckGain_ = std::max(targetGain, currentDuckGain_ - rampPerFrame);
                    outStereo[(i + k) * 2 + 0] += curMusic_.samples[(curMusicFrame_ + k) * 2 + 0] * currentDuckGain_;
                    outStereo[(i + k) * 2 + 1] += curMusic_.samples[(curMusicFrame_ + k) * 2 + 1] * currentDuckGain_;
                }
                curMusicFrame_ += toMix;
                i += toMix;
            }
        }
    }

    // 3. 1000 Hz SMPTE Standby Test Tone (with 150 ms linear fade out)
    if (toneActive_) {
        const double inc = 2.0 * kPi * 1000.0 / SAMPLE_RATE;
        const float fadeStep = 0.125f / (0.15f * SAMPLE_RATE);
        for (int i = 0; i < numFrames; ++i) {
            float s = static_cast<float>(std::sin(tonePhase_)) * toneGain_;
            tonePhase_ += inc;
            if (tonePhase_ > 2.0 * kPi) tonePhase_ -= 2.0 * kPi;
            outStereo[i * 2 + 0] += s;
            outStereo[i * 2 + 1] += s;
            if (toneFadingOut_) {
                toneGain_ = std::max(0.0f, toneGain_ - fadeStep);
                if (toneGain_ <= 0.0001f) {
                    toneActive_ = false;
                    toneFadingOut_ = false;
                    break;
                }
            }
        }
    }

    // Soft clip guard
    for (int i = 0; i < numFrames * 2; ++i) {
        outStereo[i] = std::clamp(outStereo[i], -0.98f, 0.98f);
    }
}

void AudioEngine::enqueueVoiceClips(const std::vector<std::string>& filePaths) {
    if (!audioEnabled_ || filePaths.empty() || !alive_) return;
    uint64_t gen = voiceGen_.fetch_add(1, std::memory_order_acq_rel) + 1;
    {
        std::lock_guard<std::mutex> lk(voiceJobMu_);
        pendingVoiceJob_.gen = gen;
        pendingVoiceJob_.filePaths = filePaths;
        hasVoiceJob_ = true;
    }
    voiceJobCv_.notify_one();
}

void AudioEngine::playCC(int temp, const std::string& condNarration) {
    if (!cfg_.audio.narrations || !audioEnabled_) return;
    std::string base = cfg_.vocallocalBaseDir();
    int introIdx = (std::rand() % 2) + 1;
    std::string tempName = (temp < 0) ? ("M" + std::to_string(std::abs(temp))) : std::to_string(temp);

    std::vector<std::string> clips = {
        base + "/CC_INTRO" + std::to_string(introIdx) + ".wav",
        base + "/temp/" + tempName + ".wav",
        base + "/cond/" + condNarration + ".wav"
    };
    enqueueVoiceClips(clips);
}

void AudioEngine::playLF(const LocalForecastPeriod& period, int slideDelayMs) {
    if (!cfg_.audio.narrations || !audioEnabled_) return;
    std::string base = cfg_.vocallocalBaseDir();
    int budgetMs = std::max(4000, slideDelayMs - 1000);
    int usedMs = 0;

    // 1. Day name mapping
    std::string dayKey = period.rawName.empty() ? period.name : period.rawName;
    std::string lo = TextRenderer::toLowerFr(dayKey);
    std::string dayFile;
    if (lo.find("aujourd") != std::string::npos || lo.find("today") != std::string::npos) dayFile = "Today";
    else if (lo.find("ce soir") != std::string::npos || lo.find("tonight") != std::string::npos) dayFile = "Tonight";
    else if (lo.find("cette nuit") != std::string::npos || lo.find("overnight") != std::string::npos) dayFile = "Overnight";
    else if (lo.find("après-midi") != std::string::npos || lo.find("afternoon") != std::string::npos) dayFile = "This_Afternoon";
    else {
        static const std::pair<const char*, const char*> kDays[] = {
            {"dimanche", "Sunday"}, {"sunday", "Sunday"},
            {"lundi", "Monday"}, {"monday", "Monday"},
            {"mardi", "Tuesday"}, {"tuesday", "Tuesday"},
            {"mercredi", "Wednesday"}, {"wednesday", "Wednesday"},
            {"jeudi", "Thursday"}, {"thursday", "Thursday"},
            {"vendredi", "Friday"}, {"friday", "Friday"},
            {"samedi", "Saturday"}, {"saturday", "Saturday"}
        };
        for (const auto& [fr, en] : kDays) {
            if (lo.find(fr) != std::string::npos) {
                bool night = (lo.find("soir") != std::string::npos || lo.find("nuit") != std::string::npos || lo.find("night") != std::string::npos);
                dayFile = std::string(en) + (night ? "_Night" : "");
                break;
            }
        }
    }

    std::string dayAudio = dayFile.empty() ? "" : (base + "/dayname/" + dayFile + ".wav");
    std::string longformAudio, shortcastAudio, highlowAudio, precipAudio, windDirAudio, windSpdAudio;
    int precipMs = 0, windMs = 0;

    auto scIt = shortcastByCode_.find(period.iconCode);
    if (scIt != shortcastByCode_.end()) {
        shortcastAudio = base + "/shortcast/" + scIt->second.name + ".wav";
    }

    // Parse sentences in rawDesc
    std::string src = period.rawDesc.empty() ? period.desc : period.rawDesc;
    size_t pos = 0;
    while (pos < src.size()) {
        size_t dot = src.find(". ", pos);
        std::string sent = (dot == std::string::npos) ? src.substr(pos) : src.substr(pos, dot - pos);
        if (!sent.empty() && sent.back() == '.') sent.pop_back();

        if (longformAudio.empty()) {
            auto it = longform_.find(sent);
            if (it != longform_.end()) {
                longformAudio = base + "/longform/" + it->second.name + ".wav";
                usedMs += it->second.durationMs;
            }
        }
        if (highlowAudio.empty()) {
            std::smatch m;
            static const std::regex kHlRe(R"((?:High|Low|Max|Min|Maximum|Minimum)\s+(?:around|near|près de|autour de\s+|de\s+)?(-?\d+))", std::regex::icase);
            if (std::regex_search(sent, m, kHlRe)) {
                std::string kind = TextRenderer::toLowerFr(m[0].str());
                bool isHi = (kind.find("high") != std::string::npos || kind.find("max") != std::string::npos);
                int num = std::atoi(m[1].str().c_str());
                std::string numStr = (num < 0) ? ("M" + std::to_string(std::abs(num))) : std::to_string(num);
                highlowAudio = base + "/highlow/" + (isHi ? "HIGH_" : "LOW_") + numStr + ".wav";
                usedMs += 1500;
            }
        }
        if (precipAudio.empty()) {
            auto it = precip_.find(sent);
            if (it != precip_.end()) {
                precipAudio = base + "/precip/" + it->second.name + ".wav";
                precipMs = it->second.durationMs;
            }
        }
        if (windDirAudio.empty()) {
            std::smatch m;
            static const std::regex kWindRe(R"((?:Winds|Vents)\s+([A-Za-z]+)\s+(?:at|de)\s+(\d+)\s*(?:to|à)\s*(\d+))", std::regex::icase);
            if (std::regex_search(sent, m, kWindRe)) {
                std::string dir = TextRenderer::toUpperFr(m[1].str());
                for (char& c : dir) if (c == 'O') c = 'W';
                windDirAudio = base + "/winds/W_" + dir + ".wav";
                windSpdAudio = base + "/winds/AT_" + m[2].str() + "_" + m[3].str() + ".wav";
                windMs = 3000;
            }
        }
        if (dot == std::string::npos) break;
        pos = dot + 2;
    }

    std::vector<std::string> clips;
    if (!dayAudio.empty()) clips.push_back(dayAudio);
    if (!longformAudio.empty()) clips.push_back(longformAudio);
    else if (!shortcastAudio.empty()) clips.push_back(shortcastAudio);
    if (!highlowAudio.empty()) clips.push_back(highlowAudio);

    bool addPrecip = !precipAudio.empty() && (usedMs + precipMs <= budgetMs);
    if (addPrecip) usedMs += precipMs;
    bool addWind = !windDirAudio.empty() && (usedMs + windMs <= budgetMs);
    if (addWind) {
        clips.push_back(windDirAudio);
        if (!windSpdAudio.empty()) clips.push_back(windSpdAudio);
    }
    if (addPrecip) clips.push_back(precipAudio);

    if (clips.empty()) clips.push_back(base + "/DAYPART_DEFAULT1.wav");
    enqueueVoiceClips(clips);
}

void AudioEngine::playEF() {
    if (!cfg_.audio.narrations || !audioEnabled_) return;
    std::string base = cfg_.vocallocalBaseDir();
    int idx = (std::rand() % 3) + 1;
    enqueueVoiceClips({base + "/weekahead/7DAY_DEFAULT" + std::to_string(idx) + ".wav"});
}

void AudioEngine::playRadar() {
    if (!cfg_.audio.narrations || !audioEnabled_) return;
    std::string base = cfg_.vocallocalBaseDir();
    enqueueVoiceClips({base + "/doppler/LRADAR_DEFAULT1.wav"});
}

void AudioEngine::playSevere(const std::string& alertName) {
    if (!audioEnabled_) return;
    std::string base = cfg_.vocallocalBaseDir();
    std::string lo = TextRenderer::toLowerFr(alertName);
    std::string voice = "BULLETIN_DEFAULT.wav";
    if (lo.find("tornad") != std::string::npos) voice = "TORNADO_DEFAULT.wav";
    else if (lo.find("orage") != std::string::npos || lo.find("thunderstorm") != std::string::npos) voice = "TSTORM_DEFAULT.wav";
    else if (lo.find("crue") != std::string::npos || lo.find("inond") != std::string::npos || lo.find("flood") != std::string::npos) voice = "FFLOOD_DEFAULT.wav";

    enqueueVoiceClips({
        base + "/beep.wav",
        base + "/" + voice,
        base + "/beep.wav"
    });
}

void AudioEngine::playBulletinTTS(const WeatherAlert& alert, const std::string& introNarrationCode,
                                  bool includeIntro, std::function<void(int totalMs)> onDurationReady) {
    if (!audioEnabled_) return;
    std::string base = cfg_.vocallocalBaseDir();
    std::vector<std::string> introPaths;
    if (includeIntro) {
        if (!introNarrationCode.empty()) {
            introPaths.push_back(base + "/bulletin/" + introNarrationCode + ".wav");
            introPaths.push_back(base + "/bulletin/I.wav");
        } else {
            std::string lo = TextRenderer::toLowerFr(alert.name);
            if (lo.find("tornad") != std::string::npos) introPaths.push_back(base + "/TORNADO_DEFAULT.wav");
            else if (lo.find("orage") != std::string::npos || lo.find("thunderstorm") != std::string::npos) introPaths.push_back(base + "/TSTORM_DEFAULT.wav");
            else if (lo.find("crue") != std::string::npos || lo.find("inond") != std::string::npos || lo.find("flood") != std::string::npos) introPaths.push_back(base + "/FFLOOD_DEFAULT.wav");
            else introPaths.push_back(base + "/BULLETIN_DEFAULT.wav");
        }
    }

    // Build speech text identically to slides.js
    std::string speech = alert.name;
    if (!alert.headline.empty()) speech += ". " + alert.headline;
    if (!alert.area.empty()) speech += ". " + alert.area;
    if (!alert.description.empty()) speech += ". " + alert.description;

    std::string apiBase = cfg_.apiBaseUrl;

    uint64_t gen = voiceGen_.fetch_add(1, std::memory_order_acq_rel) + 1;
    auto doneFlag = std::make_shared<std::atomic<bool>>(false);

    std::lock_guard<std::mutex> lk(ttsThreadMu_);
    pruneFinishedTtsLocked();
    ttsThreads_.push_back({doneFlag, std::thread([this, gen, doneFlag, introPaths, speech, apiBase, onDurationReady]() {
        struct DoneGuard {
            std::shared_ptr<std::atomic<bool>> flag;
            ~DoneGuard() { if (flag) flag->store(true, std::memory_order_release); }
        } guard{doneFlag};

        if (!alive_ || voiceGen_.load(std::memory_order_acquire) != gen) return;
        std::vector<PcmBuffer> queue;
        int totalMs = 0;

        for (const auto& p : introPaths) {
            if (!alive_ || voiceGen_.load(std::memory_order_acquire) != gen) return;
            PcmBuffer b;
            if (decodeFile(p, b)) {
                totalMs += b.durationMs() + 50;
                queue.push_back(std::move(b));
            }
        }

        if (!apiBase.empty() && !speech.empty() && voiceGen_.load(std::memory_order_acquire) == gen) {
            std::string url = apiBase + "/api/tts?text=" + HttpClient::urlEncode(speech.substr(0, 2200));
            HttpResponse resp = HttpClient::get(url, 8000);
            if (resp.ok() && !resp.body.empty() && voiceGen_.load(std::memory_order_acquire) == gen) {
                PcmBuffer ttsBuf;
                if (decodeWavMemory(resp.body.data(), resp.body.size(), ttsBuf)) {
                    totalMs += ttsBuf.durationMs();
                    queue.push_back(std::move(ttsBuf));
                }
            }
        }

        if (!alive_ || voiceGen_.load(std::memory_order_acquire) != gen) return;
        if (!queue.empty()) {
            std::lock_guard<std::mutex> vlk(voiceMu_);
            if (voiceGen_.load(std::memory_order_acquire) != gen) return;
            voiceQueue_.clear();
            curVoiceFrame_ = 0;
            voiceGapSamples_ = 0;
            for (auto& b : queue) voiceQueue_.push_back(std::move(b));
        }
        if (onDurationReady && totalMs > 0 && voiceGen_.load(std::memory_order_acquire) == gen) {
            onDurationReady(totalMs);
        }
    })});
}
