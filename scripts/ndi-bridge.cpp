#include <iostream>
#include <iomanip>
#include <string>
#include <vector>
#include <deque>
#include <memory>
#include <mutex>
#include <condition_variable>
#include <chrono>
#include <thread>
#include <atomic>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <algorithm>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <poll.h>
#include <fcntl.h>

#include <Processing.NDI.Lib.h>
#include <Processing.NDI.utilities.h>
#include <Processing.NDI.Find.h>
#include <Processing.NDI.Recv.h>

using SteadyClock = std::chrono::steady_clock;

static std::atomic<bool> g_running(true);

static void sig_handler(int) {
    g_running.store(false);
}

// Case-insensitive substring matching helper
static bool contains_ci(const std::string& str, const std::string& substr) {
    if (substr.empty()) return true;
    auto it = std::search(
        str.begin(), str.end(),
        substr.begin(), substr.end(),
        [](char ch1, char ch2) { return std::tolower(ch1) == std::tolower(ch2); }
    );
    return (it != str.end());
}

static std::string fourcc_to_pixfmt(NDIlib_FourCC_video_type_e fourcc) {
    switch (fourcc) {
        case NDIlib_FourCC_type_RGBA:
        case NDIlib_FourCC_type_RGBX:
            return "rgba";
        case NDIlib_FourCC_type_BGRA:
        case NDIlib_FourCC_type_BGRX:
            return "bgra";
        case NDIlib_FourCC_type_UYVY:
        default:
            return "uyvy422";
    }
}

static int fourcc_bytes_per_pixel(NDIlib_FourCC_video_type_e fourcc) {
    switch (fourcc) {
        case NDIlib_FourCC_type_RGBA:
        case NDIlib_FourCC_type_RGBX:
        case NDIlib_FourCC_type_BGRA:
        case NDIlib_FourCC_type_BGRX:
            return 4;
        case NDIlib_FourCC_type_UYVY:
        default:
            return 2;
    }
}

static bool write_all(int fd, const uint8_t* data, size_t len) {
    size_t written = 0;
    struct pollfd pfd{};
    pfd.fd = fd;
    pfd.events = POLLOUT;

    while (written < len && g_running.load()) {
        int ret = poll(&pfd, 1, 100);
        if (ret < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (ret == 0) {
            continue;
        }
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            return false;
        }
        if (pfd.revents & POLLOUT) {
            ssize_t n = write(fd, data + written, len - written);
            if (n > 0) {
                written += static_cast<size_t>(n);
            } else if (n < 0) {
                if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
                return false;
            } else {
                return false;
            }
        }
    }
    return (written == len);
}

// ============================================================================
// Sender Mode: Shared Monotonic Timecode + Zero-Blocking Async Video + UDP PCM
// ============================================================================

static std::atomic<int64_t> g_sender_epoch_ns{0};

static int64_t sender_timecode_100ns() {
    int64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(SteadyClock::now().time_since_epoch()).count();
    int64_t epoch_ns = g_sender_epoch_ns.load(std::memory_order_relaxed);
    return (now_ns - epoch_ns) / 100;
}

// Audio receiver worker thread (reads raw 16-bit 48kHz stereo PCM over UDP from intellistar-gl/FFmpeg)
static void sender_audio_worker(NDIlib_send_instance_t pNDI, int port, std::atomic<long long>* audio_packets_counter) {
    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) {
        std::cerr << "[NDI-Bridge] Warning: Could not create audio UDP socket.\n";
        return;
    }

    int reuse = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    int rcvbuf = 1048576;
    setsockopt(sock, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    addr.sin_addr.s_addr = inet_addr("127.0.0.1");

    if (bind(sock, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        std::cerr << "[NDI-Bridge] Warning: Could not bind audio UDP port " << port << ".\n";
        close(sock);
        return;
    }

    struct pollfd pfd{};
    pfd.fd = sock;
    pfd.events = POLLIN;

    std::vector<uint8_t> recv_buf(16384);
    NDIlib_audio_frame_interleaved_16s_t audio_frame{};
    audio_frame.sample_rate = 48000;
    audio_frame.no_channels = 2;
    audio_frame.reference_level = 0;

    while (g_running.load()) {
        int ret = poll(&pfd, 1, 200);
        if (ret > 0 && (pfd.revents & POLLIN)) {
            ssize_t bytes = recv(sock, recv_buf.data(), recv_buf.size(), 0);
            if (bytes > 0) {
                int samples = static_cast<int>(bytes / (2 * sizeof(int16_t)));
                if (samples > 0) {
                    audio_frame.no_samples = samples;
                    audio_frame.timecode = sender_timecode_100ns();
                    audio_frame.p_data = reinterpret_cast<int16_t*>(recv_buf.data());
                    NDIlib_util_send_send_audio_interleaved_16s(pNDI, &audio_frame);
                    (*audio_packets_counter)++;
                }
            }
        }
    }

    close(sock);
}

// ============================================================================
// Discovery Mode
// ============================================================================

static int run_list(const std::string& extra_ips) {
    if (!NDIlib_initialize()) {
        std::cerr << "[NDI-Bridge] Fatal: NDIlib_initialize() failed.\n";
        return 1;
    }
    const char* p_ips = extra_ips.empty() ? nullptr : extra_ips.c_str();
    NDIlib_find_create_t find_desc(true, nullptr, p_ips);
    NDIlib_find_instance_t pFind = NDIlib_find_create_v2(&find_desc);
    if (!pFind) {
        std::cerr << "[NDI-Bridge] Fatal: Failed to create NDI source finder.\n";
        NDIlib_destroy();
        return 1;
    }

    std::cout << "[NDI-Bridge] Scanning for active NDI sources"
              << (extra_ips.empty() ? "" : " on " + extra_ips) << " (2s)...\n" << std::flush;
    NDIlib_find_wait_for_sources(pFind, 2000);
    uint32_t num = 0;
    const NDIlib_source_t* sources = NDIlib_find_get_current_sources(pFind, &num);

    if (num == 0) {
        std::cout << "[NDI-Bridge] No active NDI sources found on the local network.\n";
    } else {
        std::cout << "[NDI-Bridge] Found " << num << " active NDI source(s):\n";
        for (uint32_t i = 0; i < num; i++) {
            std::cout << "  - \"" << sources[i].p_ndi_name << "\" ("
                      << (sources[i].p_url_address ? sources[i].p_url_address : "") << ")\n";
        }
    }

    NDIlib_find_destroy(pFind);
    NDIlib_destroy();
    return 0;
}

// ============================================================================
// Receiver Mode: Wall-Clock CFR Video Pacer + Drift-Locked Audio Synchronizer
// Both stdout rawvideo and UDP/FIFO s16le PCM are paced from ONE shared
// steady_clock origin so cumulative A/V drift stays mathematically 0ms forever.
// ============================================================================

struct VideoFrameItem {
    std::vector<uint8_t> data;
    int xres = 0;
    int yres = 0;
    int line_stride = 0;
    int bytes_per_pixel = 2;
    uint64_t seq = 0;
};

struct ReceiverSyncState {
    std::mutex video_mu;
    std::condition_variable sync_cv;
    std::shared_ptr<VideoFrameItem> latest_video;
    bool sync_ready = false;
    bool first_video_written = false;
    SteadyClock::time_point sync_origin{};
    int fps_n = 30;
    int fps_d = 1;

    std::mutex audio_mu;
    std::deque<int16_t> audio_pcm; // interleaved stereo 48kHz s16le samples
    int audio_sample_rate = 48000;
    int audio_channels = 2;

    // Telemetry counters
    std::atomic<uint64_t> video_in{0};
    std::atomic<uint64_t> video_out{0};
    std::atomic<uint64_t> video_dup{0};
    std::atomic<uint64_t> video_skip{0};
    std::atomic<uint64_t> audio_pkts_in{0};
    std::atomic<uint64_t> audio_chunks_out{0};
    std::atomic<uint64_t> audio_silence_chunks{0};
    std::atomic<uint64_t> audio_trimmed_frames{0};
};

static void receiver_video_writer(ReceiverSyncState* st) {
    int flags = fcntl(STDOUT_FILENO, F_GETFL, 0);
    if (flags >= 0) {
        fcntl(STDOUT_FILENO, F_SETFL, flags | O_NONBLOCK);
    }

    // Wait for first video frame to lock sync_origin and framerate
    {
        std::unique_lock<std::mutex> lk(st->video_mu);
        st->sync_cv.wait(lk, [st] { return st->sync_ready || !g_running.load(); });
    }
    if (!g_running.load()) return;

    const SteadyClock::time_point origin = st->sync_origin;
    const uint64_t fps_n = static_cast<uint64_t>(std::max(1, st->fps_n));
    const uint64_t fps_d = static_cast<uint64_t>(std::max(1, st->fps_d));

    uint64_t out_idx = 0;
    uint64_t last_seq = 0;

    while (g_running.load()) {
        // Target wall-clock instant for frame `out_idx`
        uint64_t ns_offset = (out_idx * 1000000000ULL * fps_d) / fps_n;
        auto target_time = origin + std::chrono::nanoseconds(ns_offset);
        auto now = SteadyClock::now();
        if (now < target_time) {
            std::this_thread::sleep_until(target_time);
        }
        if (!g_running.load()) break;

        std::shared_ptr<VideoFrameItem> frame;
        {
            std::lock_guard<std::mutex> lk(st->video_mu);
            frame = st->latest_video;
        }
        if (!frame) continue;

        if (out_idx > 0) {
            if (frame->seq == last_seq) {
                st->video_dup.fetch_add(1, std::memory_order_relaxed);
            } else if (frame->seq > last_seq + 1) {
                st->video_skip.fetch_add(frame->seq - last_seq - 1, std::memory_order_relaxed);
            }
        }
        last_seq = frame->seq;

        const size_t row_bytes = static_cast<size_t>(frame->xres) * static_cast<size_t>(frame->bytes_per_pixel);
        bool ok = false;
        if (static_cast<size_t>(frame->line_stride) == row_bytes) {
            ok = write_all(STDOUT_FILENO, frame->data.data(), row_bytes * static_cast<size_t>(frame->yres));
        } else if (static_cast<size_t>(frame->line_stride) > row_bytes) {
            const uint8_t* row = frame->data.data();
            ok = true;
            for (int y = 0; y < frame->yres && g_running.load(); y++) {
                if (!write_all(STDOUT_FILENO, row, row_bytes)) {
                    ok = false;
                    break;
                }
                row += frame->line_stride;
            }
        } else {
            std::cerr << "[NDI-Bridge] Invalid line_stride (" << frame->line_stride
                      << ") < row_bytes (" << row_bytes << "), stopping.\n" << std::flush;
            ok = false;
        }

        if (!ok) {
            g_running.store(false);
            st->sync_cv.notify_all();
            break;
        }

        out_idx++;
        st->video_out.store(out_idx, std::memory_order_relaxed);

        if (out_idx == 1) {
            {
                std::lock_guard<std::mutex> lk(st->video_mu);
                st->first_video_written = true;
            }
            st->sync_cv.notify_all();
        }
    }
}

static void receiver_audio_writer(ReceiverSyncState* st, int audio_sock, sockaddr_in audio_dest, int audio_fifo_fd) {
    // Wait until frame #1 has been pushed into FFmpeg stdin so FFmpeg opens the audio input
    {
        std::unique_lock<std::mutex> lk(st->video_mu);
        st->sync_cv.wait(lk, [st] { return st->first_video_written || !g_running.load(); });
    }
    if (!g_running.load()) return;

    const SteadyClock::time_point origin = st->sync_origin;
    constexpr int kSampleRate = 48000;
    constexpr int kChannels = 2;
    constexpr int kChunkFrames = 960; // exact 20ms @ 48kHz
    constexpr size_t kChunkSamples = static_cast<size_t>(kChunkFrames) * kChannels;
    // Target jitter cushion = 60ms (3 chunks); trim only if backlog exceeds 160ms (8 chunks)
    constexpr size_t kMaxBacklogSamples = static_cast<size_t>(kSampleRate * 160 / 1000) * kChannels;
    constexpr size_t kTargetBacklogSamples = static_cast<size_t>(kSampleRate * 60 / 1000) * kChannels;

    std::vector<int16_t> out_buf(kChunkSamples, 0);
    uint64_t chunk_idx = 0;

    while (g_running.load()) {
        // Emit 20ms audio chunk locked to the EXACT same steady_clock origin as CFR video
        auto target_time = origin + std::chrono::milliseconds((chunk_idx + 1) * 20ULL);
        auto now = SteadyClock::now();
        if (now < target_time) {
            std::this_thread::sleep_until(target_time);
        }
        if (!g_running.load()) break;

        bool had_underrun = false;
        {
            std::lock_guard<std::mutex> lk(st->audio_mu);
            // If network jitter or clock crystal skew pushed backlog > 160ms, trim oldest samples to 60ms
            if (st->audio_pcm.size() > kMaxBacklogSamples) {
                size_t to_drop = st->audio_pcm.size() - kTargetBacklogSamples;
                // Keep stereo frame alignment
                to_drop -= (to_drop % kChannels);
                st->audio_pcm.erase(st->audio_pcm.begin(), st->audio_pcm.begin() + static_cast<std::ptrdiff_t>(to_drop));
                st->audio_trimmed_frames.fetch_add(to_drop / kChannels, std::memory_order_relaxed);
            }

            size_t avail = std::min(kChunkSamples, st->audio_pcm.size());
            if (avail > 0) {
                std::copy(st->audio_pcm.begin(), st->audio_pcm.begin() + static_cast<std::ptrdiff_t>(avail), out_buf.begin());
                st->audio_pcm.erase(st->audio_pcm.begin(), st->audio_pcm.begin() + static_cast<std::ptrdiff_t>(avail));
            }
            if (avail < kChunkSamples) {
                std::fill(out_buf.begin() + static_cast<std::ptrdiff_t>(avail), out_buf.end(), 0);
                had_underrun = true;
            }
        }

        if (had_underrun) {
            st->audio_silence_chunks.fetch_add(1, std::memory_order_relaxed);
        }

        const size_t byte_len = out_buf.size() * sizeof(int16_t);
        if (audio_sock >= 0) {
            sendto(audio_sock, out_buf.data(), byte_len, 0,
                   reinterpret_cast<const struct sockaddr*>(&audio_dest), sizeof(audio_dest));
        }
        if (audio_fifo_fd >= 0) {
            write_all(audio_fifo_fd, reinterpret_cast<const uint8_t*>(out_buf.data()), byte_len);
        }

        chunk_idx++;
        st->audio_chunks_out.store(chunk_idx, std::memory_order_relaxed);
    }
}

static int run_receiver(const std::string& target_source, const std::string& extra_ips, int audio_port,
                        const std::string& audio_fifo, int expect_width, int expect_height,
                        const std::string& expect_pixfmt, int cli_fps_n, int cli_fps_d) {
    if (!NDIlib_initialize()) {
        std::cerr << "[NDI-Bridge] Fatal: NDIlib_initialize() failed.\n";
        return 1;
    }

    const char* p_ips = extra_ips.empty() ? nullptr : extra_ips.c_str();
    NDIlib_find_create_t find_desc(true, nullptr, p_ips);
    NDIlib_find_instance_t pFind = NDIlib_find_create_v2(&find_desc);
    if (!pFind) {
        std::cerr << "[NDI-Bridge] Fatal: Failed to create NDI finder.\n";
        NDIlib_destroy();
        return 1;
    }

    std::cerr << "[NDI-Bridge] Searching for NDI source matching '" << target_source << "'"
              << (extra_ips.empty() ? "" : " on " + extra_ips) << "...\n" << std::flush;

    NDIlib_source_t matched_source{};
    bool found = false;

    while (g_running.load() && !found) {
        NDIlib_find_wait_for_sources(pFind, 1000);
        uint32_t num = 0;
        const NDIlib_source_t* sources = NDIlib_find_get_current_sources(pFind, &num);
        for (uint32_t i = 0; i < num; i++) {
            std::string sname = sources[i].p_ndi_name ? sources[i].p_ndi_name : "";
            if (target_source.empty() || contains_ci(sname, target_source)) {
                matched_source = sources[i];
                found = true;
                break;
            }
        }
        if (!found && g_running.load()) {
            std::cerr << "[NDI-Bridge] Waiting for '" << target_source << "' to appear on network...\n" << std::flush;
        }
    }

    if (!found || !g_running.load()) {
        NDIlib_find_destroy(pFind);
        NDIlib_destroy();
        return 0;
    }

    std::cerr << "[NDI-Bridge] Connected to '" << matched_source.p_ndi_name << "' ("
              << (matched_source.p_url_address ? matched_source.p_url_address : "auto") << ")...\n" << std::flush;

    NDIlib_recv_create_v3_t recv_desc;
    recv_desc.source_to_connect_to = matched_source;
    recv_desc.color_format = NDIlib_recv_color_format_UYVY_RGBA;
    recv_desc.bandwidth = NDIlib_recv_bandwidth_highest;
    recv_desc.allow_video_fields = false;

    NDIlib_recv_instance_t pNDI_recv = NDIlib_recv_create_v3(&recv_desc);
    if (!pNDI_recv) {
        std::cerr << "[NDI-Bridge] Fatal: Failed to create NDI receiver.\n";
        NDIlib_find_destroy(pFind);
        NDIlib_destroy();
        return 1;
    }

    int audio_sock = -1;
    sockaddr_in audio_dest{};
    int audio_fifo_fd = -1;

    if (audio_port > 0) {
        audio_sock = socket(AF_INET, SOCK_DGRAM, 0);
        if (audio_sock >= 0) {
            int sndbuf = 1048576;
            setsockopt(audio_sock, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
            audio_dest.sin_family = AF_INET;
            audio_dest.sin_port = htons(static_cast<uint16_t>(audio_port));
            audio_dest.sin_addr.s_addr = inet_addr("127.0.0.1");
        }
    }

    if (!audio_fifo.empty()) {
        audio_fifo_fd = open(audio_fifo.c_str(), O_WRONLY | O_NONBLOCK);
    }

    std::cerr << "[NDI-Bridge] Streaming drift-locked CFR video to stdout + wall-clock audio...\n" << std::flush;

    ReceiverSyncState sync;
    if (cli_fps_n > 0 && cli_fps_d > 0) {
        sync.fps_n = cli_fps_n;
        sync.fps_d = cli_fps_d;
    }

    std::thread video_writer(receiver_video_writer, &sync);
    std::thread audio_writer(receiver_audio_writer, &sync, audio_sock, audio_dest, audio_fifo_fd);

    int active_w = expect_width;
    int active_h = expect_height;
    std::string active_pixfmt = expect_pixfmt;
    int consecutive_none = 0;
    auto last_stats_time = SteadyClock::now();

    while (g_running.load()) {
        NDIlib_video_frame_v2_t v_frame;
        NDIlib_audio_frame_v2_t a_frame;

        NDIlib_frame_type_e type = NDIlib_recv_capture_v2(pNDI_recv, &v_frame, &a_frame, nullptr, 200);
        if (type == NDIlib_frame_type_error) {
            std::cerr << "[NDI-Bridge] Connection lost to NDI source.\n" << std::flush;
            break;
        } else if (type == NDIlib_frame_type_none) {
            consecutive_none++;
            if (sync.video_in.load() > 0 && consecutive_none >= 20) {
                std::cerr << "[NDI-Bridge] Broadcaster stream ended (idle timeout).\n" << std::flush;
                break;
            }
            continue;
        }

        consecutive_none = 0;

        if (type == NDIlib_frame_type_video) {
            if (v_frame.p_data && v_frame.xres > 0 && v_frame.yres > 0) {
                std::string frame_pixfmt = fourcc_to_pixfmt(v_frame.FourCC);
                int bpp = fourcc_bytes_per_pixel(v_frame.FourCC);

                if (active_w > 0 && active_h > 0 &&
                    (v_frame.xres != active_w || v_frame.yres != active_h)) {
                    std::cerr << "[NDI-Bridge] Resolution mismatch/change (expected "
                              << active_w << "x" << active_h << ", got "
                              << v_frame.xres << "x" << v_frame.yres << "). Exiting to re-probe...\n" << std::flush;
                    NDIlib_recv_free_video_v2(pNDI_recv, &v_frame);
                    break;
                }
                if (!active_pixfmt.empty() && frame_pixfmt != active_pixfmt) {
                    std::cerr << "[NDI-Bridge] Pixel format mismatch/change (expected "
                              << active_pixfmt << ", got " << frame_pixfmt
                              << "). Exiting to re-probe...\n" << std::flush;
                    NDIlib_recv_free_video_v2(pNDI_recv, &v_frame);
                    break;
                }

                uint64_t in_count = sync.video_in.fetch_add(1, std::memory_order_relaxed) + 1;
                auto item = std::make_shared<VideoFrameItem>();
                item->xres = v_frame.xres;
                item->yres = v_frame.yres;
                item->line_stride = v_frame.line_stride_in_bytes;
                item->bytes_per_pixel = bpp;
                item->seq = in_count;
                size_t total_size = static_cast<size_t>(v_frame.line_stride_in_bytes) * static_cast<size_t>(v_frame.yres);
                item->data.resize(total_size);
                std::memcpy(item->data.data(), v_frame.p_data, total_size);

                bool trigger_start = false;
                {
                    std::lock_guard<std::mutex> lk(sync.video_mu);
                    sync.latest_video = std::move(item);
                    if (!sync.sync_ready) {
                        active_w = v_frame.xres;
                        active_h = v_frame.yres;
                        active_pixfmt = frame_pixfmt;
                        if (cli_fps_n <= 0 && v_frame.frame_rate_N > 0 && v_frame.frame_rate_D > 0) {
                            sync.fps_n = v_frame.frame_rate_N;
                            sync.fps_d = v_frame.frame_rate_D;
                        }
                        sync.sync_origin = SteadyClock::now();
                        sync.sync_ready = true;
                        trigger_start = true;
                        std::cerr << "[NDI-Bridge] Locked CFR video & master clock: "
                                  << active_w << "x" << active_h << " @ "
                                  << sync.fps_n << "/" << sync.fps_d << "fps ("
                                  << active_pixfmt << ", " << bpp << " bpp, stride="
                                  << v_frame.line_stride_in_bytes << ")\n" << std::flush;
                    }
                }
                if (trigger_start) {
                    sync.sync_cv.notify_all();
                }
            }
            NDIlib_recv_free_video_v2(pNDI_recv, &v_frame);
        } else if (type == NDIlib_frame_type_audio) {
            if (a_frame.p_data && a_frame.no_samples > 0 && sync.video_in.load(std::memory_order_relaxed) > 0) {
                int ch = a_frame.no_channels > 0 ? a_frame.no_channels : 2;
                NDIlib_audio_frame_interleaved_16s_t interleaved{};
                interleaved.reference_level = 0;
                std::vector<int16_t> pcm_buf(static_cast<size_t>(a_frame.no_samples) * static_cast<size_t>(ch));
                interleaved.p_data = pcm_buf.data();
                NDIlib_util_audio_to_interleaved_16s_v2(&a_frame, &interleaved);

                std::lock_guard<std::mutex> lk(sync.audio_mu);
                if (ch == 2) {
                    sync.audio_pcm.insert(sync.audio_pcm.end(), pcm_buf.begin(), pcm_buf.end());
                } else {
                    for (int s = 0; s < a_frame.no_samples; ++s) {
                        int16_t l = pcm_buf[static_cast<size_t>(s) * static_cast<size_t>(ch)];
                        int16_t r = (ch >= 2) ? pcm_buf[static_cast<size_t>(s) * static_cast<size_t>(ch) + 1] : l;
                        sync.audio_pcm.push_back(l);
                        sync.audio_pcm.push_back(r);
                    }
                }
                sync.audio_pkts_in.fetch_add(1, std::memory_order_relaxed);
            }
            NDIlib_recv_free_audio_v2(pNDI_recv, &a_frame);
        }

        // Periodic 60-second A/V sync telemetry log
        auto now = SteadyClock::now();
        if (sync.sync_ready && (now - last_stats_time) >= std::chrono::seconds(60)) {
            last_stats_time = now;
            double elapsed = std::chrono::duration<double>(now - sync.sync_origin).count();
            uint64_t vout = sync.video_out.load();
            uint64_t vin = sync.video_in.load();
            uint64_t vdup = sync.video_dup.load();
            uint64_t vskip = sync.video_skip.load();
            uint64_t ach = sync.audio_chunks_out.load();
            uint64_t asil = sync.audio_silence_chunks.load();
            uint64_t atrim = sync.audio_trimmed_frames.load();
            double vid_sec = static_cast<double>(vout) * sync.fps_d / std::max(1, sync.fps_n);
            double aud_sec = static_cast<double>(ach) * 0.020;
            int delta_ms = static_cast<int>((aud_sec - vid_sec) * 1000.0);
            int buf_ms = 0;
            {
                std::lock_guard<std::mutex> lk(sync.audio_mu);
                buf_ms = static_cast<int>((sync.audio_pcm.size() / 2) * 1000 / 48000);
            }
            std::cerr << std::fixed << std::setprecision(1)
                      << "[NDI-Bridge] Sync stats: elapsed=" << elapsed << "s"
                      << " | video_out=" << vout << " (in=" << vin << ", dup=" << vdup << ", skip=" << vskip << ")"
                      << " | audio_out=" << std::setprecision(2) << aud_sec << "s"
                      << " (buf=" << buf_ms << "ms, sil=" << asil << ", trim=" << atrim << ")"
                      << " | av_delta=" << (delta_ms >= 0 ? "+" : "") << delta_ms << "ms\n"
                      << std::flush;
        }
    }

    g_running.store(false);
    sync.sync_cv.notify_all();
    if (video_writer.joinable()) video_writer.join();
    if (audio_writer.joinable()) audio_writer.join();

    if (audio_sock >= 0) close(audio_sock);
    if (audio_fifo_fd >= 0) close(audio_fifo_fd);

    NDIlib_recv_destroy(pNDI_recv);
    NDIlib_find_destroy(pFind);
    NDIlib_destroy();

    std::cerr << "[NDI-Bridge] Receiver stopped. Received " << sync.video_in.load()
              << " video frames (emitted=" << sync.video_out.load()
              << ", dup=" << sync.video_dup.load()
              << ", skip=" << sync.video_skip.load() << "), "
              << sync.audio_pkts_in.load() << " audio packets (emitted="
              << sync.audio_chunks_out.load() << " chunks, sil="
              << sync.audio_silence_chunks.load() << ").\n" << std::flush;
    return 0;
}

int main(int argc, char* argv[]) {
    bool is_list = false;
    bool is_recv = false;
    std::string stream_name = "IntelliSTAR";
    std::string extra_ips = "";
    int width = 1920;
    int height = 1080;
    int fps = 30;
    int cli_fps_n = 0;
    int cli_fps_d = 1;
    std::string pixfmt = "uyvy422";
    int audio_port = 18890;
    std::string audio_fifo = "";
    int expect_width = 0;
    int expect_height = 0;
    std::string expect_pixfmt = "";

    for (int i = 1; i < argc; i++) {
        std::string arg = argv[i];
        if (arg == "--list" || arg == "-l") {
            is_list = true;
        } else if (arg == "--recv" || arg == "-r") {
            is_recv = true;
        } else if ((arg == "--source" || arg == "-s") && i + 1 < argc) {
            stream_name = argv[++i];
            is_recv = true;
        } else if ((arg == "--name" || arg == "-n") && i + 1 < argc) {
            stream_name = argv[++i];
        } else if ((arg == "--ip" || arg == "--extra-ips") && i + 1 < argc) {
            extra_ips = argv[++i];
        } else if (arg == "--width" && i + 1 < argc) {
            width = std::stoi(argv[++i]);
        } else if (arg == "--height" && i + 1 < argc) {
            height = std::stoi(argv[++i]);
        } else if (arg == "--fps" && i + 1 < argc) {
            fps = std::stoi(argv[++i]);
            cli_fps_n = fps;
            cli_fps_d = 1;
        } else if (arg == "--fps-n" && i + 1 < argc) {
            cli_fps_n = std::stoi(argv[++i]);
        } else if (arg == "--fps-d" && i + 1 < argc) {
            cli_fps_d = std::max(1, std::stoi(argv[++i]));
        } else if (arg == "--pixfmt" && i + 1 < argc) {
            pixfmt = argv[++i];
        } else if (arg == "--expect-width" && i + 1 < argc) {
            expect_width = std::stoi(argv[++i]);
        } else if (arg == "--expect-height" && i + 1 < argc) {
            expect_height = std::stoi(argv[++i]);
        } else if (arg == "--expect-pixfmt" && i + 1 < argc) {
            expect_pixfmt = argv[++i];
        } else if (arg == "--audio-port" && i + 1 < argc) {
            audio_port = std::stoi(argv[++i]);
        } else if (arg == "--audio-fifo" && i + 1 < argc) {
            audio_fifo = argv[++i];
        } else if (arg == "--help" || arg == "-h") {
            std::cout << "Usage: ndi-bridge [options]\n\n"
                      << "General Options:\n"
                      << "  --list, -l             Discover and list active NDI sources on LAN\n"
                      << "  --ip <ip>              Target IP address to scan directly (bypasses mDNS block)\n"
                      << "  --help, -h             Show this help message\n\n"
                      << "Sender Mode (default):\n"
                      << "  --name <str>           NDI stream name (default: IntelliSTAR)\n"
                      << "  --width <int>          Video width (default: 1920)\n"
                      << "  --height <int>         Video height (default: 1080)\n"
                      << "  --fps <int>            Video framerate (default: 30)\n"
                      << "  --pixfmt <str>         Pixel format: uyvy422, bgra, rgba, rgbx (default: uyvy422)\n"
                      << "  --audio-port <int>     UDP port for incoming PCM audio (default: 18890)\n\n"
                      << "Receiver Mode:\n"
                      << "  --recv, -r             Enable drift-locked CFR receiver mode\n"
                      << "  --source <str>         NDI stream to receive (substring match, default: IntelliSTAR)\n"
                      << "  --ip <ip>              Direct IP address of broadcaster (e.g. 10.0.0.205)\n"
                      << "  --fps-n <int>          Expected CFR framerate numerator (auto-detected if omitted)\n"
                      << "  --fps-d <int>          Expected CFR framerate denominator (default: 1)\n"
                      << "  --expect-width <int>   Exit cleanly if incoming width differs (for auto re-probe)\n"
                      << "  --expect-height <int>  Exit cleanly if incoming height differs (for auto re-probe)\n"
                      << "  --expect-pixfmt <str>  Exit cleanly if incoming pixfmt differs (uyvy422|rgba|bgra)\n"
                      << "  --audio-port <int>     UDP port to forward drift-locked PCM audio to FFmpeg (default: 18890)\n"
                      << "  --audio-fifo <path>    UNIX FIFO path to stream PCM audio directly to FFmpeg\n";
            return 0;
        } else if (!arg.empty() && arg[0] != '-') {
            stream_name = arg;
        }
    }

    signal(SIGINT, sig_handler);
    signal(SIGTERM, sig_handler);
    signal(SIGPIPE, SIG_IGN);

    if (is_list) {
        return run_list(extra_ips);
    }

    if (is_recv) {
        return run_receiver(stream_name, extra_ips, audio_port, audio_fifo,
                            expect_width, expect_height, expect_pixfmt,
                            cli_fps_n, cli_fps_d);
    }

    // Sender mode: disable NDI internal video clocking (clock_video=false) so we NEVER
    // double-clock against intellistar-gl's steady_clock pacer, and use double-buffered
    // async sends with shared monotonic NDI timecodes across video & audio!
    if (!NDIlib_initialize()) {
        std::cerr << "[NDI-Bridge] Fatal: NDIlib_initialize() failed. NDI CPU requirements not met.\n";
        return 1;
    }

    NDIlib_send_create_t create_desc(stream_name.c_str(), nullptr, false, false);
    NDIlib_send_instance_t pNDI = NDIlib_send_create(&create_desc);
    if (!pNDI) {
        std::cerr << "[NDI-Bridge] Fatal: Failed to create NDI sender instance '" << stream_name << "'.\n";
        NDIlib_destroy();
        return 1;
    }

    NDIlib_FourCC_video_type_e fourcc = NDIlib_FourCC_type_UYVY;
    int bytes_per_pixel = 2;
    if (pixfmt == "bgra") {
        fourcc = NDIlib_FourCC_type_BGRA;
        bytes_per_pixel = 4;
    } else if (pixfmt == "rgba") {
        fourcc = NDIlib_FourCC_type_RGBA;
        bytes_per_pixel = 4;
    } else if (pixfmt == "rgbx") {
        fourcc = NDIlib_FourCC_type_RGBX;
        bytes_per_pixel = 4;
    }

    const size_t frame_size = static_cast<size_t>(width) * static_cast<size_t>(height) * static_cast<size_t>(bytes_per_pixel);
    const int line_stride = width * bytes_per_pixel;

    std::cerr << "[NDI-Bridge] Broadcasting '" << stream_name << "' over LAN via NDI (async zero-drift mode: "
              << width << "x" << height << " @ " << fps << "fps, "
              << pixfmt << ", audio UDP :" << audio_port << ")...\n" << std::flush;

    // Enlarge stdin receive buffer for both Node.js UNIX socketpairs and real OS pipes
    for (int sz : {4 * 1024 * 1024, 2 * 1024 * 1024, 1 * 1024 * 1024}) {
        if (setsockopt(STDIN_FILENO, SOL_SOCKET, SO_RCVBUF, &sz, sizeof(sz)) == 0) break;
    }
#ifdef F_SETPIPE_SZ
    for (int sz : {16 * 1024 * 1024, 8 * 1024 * 1024, 4 * 1024 * 1024, 1 * 1024 * 1024}) {
        if (fcntl(STDIN_FILENO, F_SETPIPE_SZ, sz) >= 0) break;
    }
#endif

    g_sender_epoch_ns.store(std::chrono::duration_cast<std::chrono::nanoseconds>(SteadyClock::now().time_since_epoch()).count(), std::memory_order_relaxed);

    std::atomic<long long> audio_packets_counter(0);
    std::thread audio_thread;
    if (audio_port > 0) {
        audio_thread = std::thread(sender_audio_worker, pNDI, audio_port, &audio_packets_counter);
    }

    NDIlib_video_frame_v2_t video_frame{};
    video_frame.xres = width;
    video_frame.yres = height;
    video_frame.FourCC = fourcc;
    video_frame.line_stride_in_bytes = line_stride;
    video_frame.frame_format_type = NDIlib_frame_format_type_progressive;
    video_frame.frame_rate_N = fps;
    video_frame.frame_rate_D = 1;
    video_frame.picture_aspect_ratio = static_cast<float>(width) / static_cast<float>(height);

    // Double-buffered async send so NDI encoding overlaps with reading the next frame from stdin
    std::vector<uint8_t> frame_buffers[2] = {
        std::vector<uint8_t>(frame_size),
        std::vector<uint8_t>(frame_size)
    };
    int cur_buf = 0;
    long long video_frames = 0;
    auto last_log = SteadyClock::now();
    SteadyClock::time_point last_frame_time{};
    bool has_last_frame_time = false;
    double max_dt_ms = 0.0;
    long long late_frames = 0;
    const double late_threshold_ms = 1350.0 / std::max(1, fps);
    long long last_v = 0;
    long long last_a = 0;

    while (g_running.load()) {
        uint8_t* dst = frame_buffers[cur_buf].data();
        size_t total_read = 0;
        while (total_read < frame_size && g_running.load()) {
            ssize_t n = read(STDIN_FILENO, dst + total_read, frame_size - total_read);
            if (n > 0) {
                total_read += static_cast<size_t>(n);
            } else if (n == 0) {
                g_running.store(false);
                break;
            } else {
                if (errno == EINTR) continue;
                std::cerr << "[NDI-Bridge] Error reading from stdin: " << strerror(errno) << "\n";
                g_running.store(false);
                break;
            }
        }

        if (total_read == frame_size) {
            if (video_frames == 0) {
                g_sender_epoch_ns.store(std::chrono::duration_cast<std::chrono::nanoseconds>(SteadyClock::now().time_since_epoch()).count(), std::memory_order_relaxed);
            }
            video_frame.p_data = dst;
            // Exact monotonic CFR timecode (100ns units) eliminates receiver jitter!
            video_frame.timecode = (static_cast<int64_t>(video_frames) * 10000000LL) / std::max(1, fps);
            NDIlib_send_send_video_async_v2(pNDI, &video_frame);
            cur_buf ^= 1;
            video_frames++;

            auto now = SteadyClock::now();
            if (has_last_frame_time) {
                double frame_dt_ms = std::chrono::duration<double, std::milli>(now - last_frame_time).count();
                if (frame_dt_ms > max_dt_ms) max_dt_ms = frame_dt_ms;
                if (frame_dt_ms > late_threshold_ms) late_frames++;
            }
            last_frame_time = now;
            has_last_frame_time = true;

            if ((now - last_log) >= std::chrono::seconds(60)) {
                double dt = std::chrono::duration<double>(now - last_log).count();
                long long cur_a = audio_packets_counter.load();
                double vfps = static_cast<double>(video_frames - last_v) / dt;
                double apkt = static_cast<double>(cur_a - last_a) / dt;
                std::cerr << std::fixed << std::setprecision(2)
                          << "[NDI-Bridge] Sender stats: video=" << vfps << "fps | audio=" << apkt
                          << "pkts/s | max_dt=" << std::setprecision(1) << max_dt_ms
                          << "ms, late=" << late_frames << "\n"
                          << std::flush;
                last_log = now;
                last_v = video_frames;
                last_a = cur_a;
                max_dt_ms = 0.0;
                late_frames = 0;
            }
        }
    }

    // Flush any in-flight async video frame before destroying buffers
    NDIlib_send_send_video_async_v2(pNDI, nullptr);

    g_running.store(false);
    if (audio_thread.joinable()) {
        audio_thread.join();
    }

    std::cerr << "[NDI-Bridge] Broadcast stopped. Transmitted " << video_frames
              << " video frames, " << audio_packets_counter.load() << " audio packets.\n" << std::flush;

    NDIlib_send_destroy(pNDI);
    NDIlib_destroy();
    return 0;
}
