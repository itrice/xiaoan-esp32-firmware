#include "background_music_player.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <memory>
#include <utility>

#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "board.h"
#include "http.h"
#include "ogg_demuxer.h"

namespace {
constexpr int kHttpTimeoutMs = 5000;
constexpr size_t kHttpReadBufferSize = 1024;
constexpr uint32_t kMusicTaskStackSize = 6144;
constexpr UBaseType_t kMusicTaskPriority = 2;
constexpr uint8_t kMusicGainPercent = 50;
constexpr const char* TAG = "BackgroundMusic";

bool IsSupportedUrl(const std::string& url) {
    return url.size() <= 512 &&
           (url.compare(0, 7, "http://") == 0 || url.compare(0, 8, "https://") == 0);
}

bool IsSafeHeaderValue(const std::string& value) {
    return !value.empty() && value.size() <= 1100 &&
           std::all_of(value.begin(), value.end(), [](unsigned char character) {
               return character >= 0x20 && character < 0x7f;
           });
}
}  // namespace

BackgroundMusicPlayer::BackgroundMusicPlayer(AudioService& audio_service)
    : audio_service_(audio_service) {}

BackgroundMusicPlayer::~BackgroundMusicPlayer() { Stop(); }

bool BackgroundMusicPlayer::Play(std::string url, std::string title) {
    return Start(std::move(url), std::move(title), {}, {});
}

bool BackgroundMusicPlayer::PlayWithAuth(std::string url, std::string title,
                                         std::string device_id,
                                         std::string authorization) {
    return Start(std::move(url), std::move(title), std::move(device_id),
                 std::move(authorization));
}

bool BackgroundMusicPlayer::Start(std::string url, std::string title, std::string device_id,
                                  std::string authorization) {
    if (!IsSupportedUrl(url)) {
        return false;
    }
    if (device_id.empty() != authorization.empty() ||
        (!device_id.empty() &&
         (!IsSafeHeaderValue(device_id) || !IsSafeHeaderValue(authorization)))) {
        return false;
    }

    uint32_t old_playback_id = 0;
    uint32_t playback_id = 0;
    uint32_t token = 0;
    bool suspended = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        old_playback_id = playback_id_;
        token = (token_ + 1) & 0x7fffffffu;
        if (token == 0) {
            token = 1;
        }
        token_ = token;
        playback_id_ = kPlaybackIdFlag | token;
        playback_id = playback_id_;
        url_ = std::move(url);
        title_ = std::move(title);
        device_id_ = std::move(device_id);
        authorization_ = std::move(authorization);
        error_.clear();
        played_next_sequence_ = 0;
        active_ = true;
        loading_ = true;
        loaded_once_ = false;
        user_paused_ = false;
        suspended = system_suspended_;
    }

    if (old_playback_id != 0) {
        audio_service_.SetPlaybackSuppressed(old_playback_id, true);
    }
    audio_service_.SetPlaybackSuppressed(playback_id, suspended);
    cv_.notify_all();

    auto* params = new StartParams{this, token, playback_id};
    if (xTaskCreate(WorkerEntry, "bg_music", kMusicTaskStackSize, params, kMusicTaskPriority,
                    nullptr) != pdPASS) {
        delete params;
        std::lock_guard<std::mutex> lock(mutex_);
        if (token_ == token) {
            active_ = false;
            loading_ = false;
            device_id_.clear();
            authorization_.clear();
            error_ = "cannot create music task";
        }
        audio_service_.SetPlaybackSuppressed(playback_id, true);
        return false;
    }
    return true;
}

void BackgroundMusicPlayer::Stop() {
    uint32_t playback_id = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!active_ && playback_id_ == 0) {
            return;
        }
        token_ = (token_ + 1) & 0x7fffffffu;
        if (token_ == 0) {
            token_ = 1;
        }
        playback_id = playback_id_;
        playback_id_ = 0;
        active_ = false;
        loading_ = false;
        loaded_once_ = false;
        user_paused_ = false;
        device_id_.clear();
        authorization_.clear();
        error_.clear();
    }
    if (playback_id != 0) {
        audio_service_.SetPlaybackSuppressed(playback_id, true);
    }
    cv_.notify_all();
}

void BackgroundMusicPlayer::Pause() {
    uint32_t playback_id = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!active_) {
            return;
        }
        user_paused_ = true;
        playback_id = playback_id_;
    }
    if (playback_id != 0) {
        audio_service_.SetPlaybackSuppressed(playback_id, true);
    }
    cv_.notify_all();
}

void BackgroundMusicPlayer::Resume() {
    uint32_t playback_id = 0;
    bool can_play = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!active_) {
            return;
        }
        user_paused_ = false;
        can_play = !system_suspended_;
        playback_id = playback_id_;
    }
    if (playback_id != 0) {
        audio_service_.SetPlaybackSuppressed(playback_id, !can_play);
    }
    cv_.notify_all();
}

void BackgroundMusicPlayer::SuspendForSystem() {
    uint32_t playback_id = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        system_suspended_ = true;
        if (active_) {
            playback_id = playback_id_;
        }
    }
    if (playback_id != 0) {
        audio_service_.SetPlaybackSuppressed(playback_id, true);
    }
    cv_.notify_all();
}

void BackgroundMusicPlayer::ResumeAfterSystem() {
    uint32_t playback_id = 0;
    bool can_play = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        system_suspended_ = false;
        if (active_ && !user_paused_) {
            playback_id = playback_id_;
            can_play = true;
        }
    }
    if (playback_id != 0) {
        audio_service_.SetPlaybackSuppressed(playback_id, !can_play);
    }
    cv_.notify_all();
}

void BackgroundMusicPlayer::OnPlaybackProgress(uint32_t playback_id,
                                               uint32_t media_position_ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!active_ || playback_id != playback_id_) {
        return;
    }
    const uint32_t next = media_position_ms + 1;
    if (next > played_next_sequence_) {
        played_next_sequence_ = next;
    }
    cv_.notify_all();
}

BackgroundMusicPlayer::Status BackgroundMusicPlayer::GetStatus() const {
    std::lock_guard<std::mutex> lock(mutex_);
    Status status;
    status.url = url_;
    status.title = title_;
    status.error = error_;
    if (!active_) {
        status.state = "stopped";
    } else if (!loaded_once_ && loading_) {
        status.state = "loading";
    } else if (user_paused_) {
        status.state = "paused";
    } else if (system_suspended_) {
        status.state = "suspended";
    } else if (!error_.empty()) {
        status.state = "reconnecting";
    } else {
        status.state = "playing";
    }
    return status;
}

bool BackgroundMusicPlayer::IsCurrent(uint32_t token) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return active_ && token == token_;
}

void BackgroundMusicPlayer::WorkerEntry(void* arg) {
    auto* params = static_cast<StartParams*>(arg);
    BackgroundMusicPlayer* player = params->player;
    const uint32_t token = params->token;
    const uint32_t playback_id = params->playback_id;
    delete params;
    player->WorkerTask(token, playback_id);
    vTaskDelete(nullptr);
}

void BackgroundMusicPlayer::WorkerTask(uint32_t token, uint32_t playback_id) {
    std::string audio_url;
    std::string device_id;
    std::string authorization;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!active_ || token != token_) {
            return;
        }
        audio_url = url_;
        device_id = device_id_;
        authorization = authorization_;
    }

    uint32_t sequence = 0;
    while (IsCurrent(token)) {
        bool request_ok = false;
        int terminal_http_status = 0;
        std::string request_error;
        auto http = Board::GetInstance().GetNetwork()->CreateHttp(0);
        if (http) {
            http->SetTimeout(kHttpTimeoutMs);
            http->SetHeader("Accept", "audio/ogg, application/ogg");
            http->SetHeader("Accept-Encoding", "identity");
            if (!authorization.empty()) {
                http->SetHeader("Device-Id", device_id);
                http->SetHeader("Authorization", authorization);
            }
            auto opened = http->Open("GET", audio_url);
            if (opened) {
                auto status = http->GetStatusCode();
                if (status && *status >= 200 && *status < 300) {
                    auto demuxer = std::make_unique<OggDemuxer>();
                    bool packet_error = false;
                    demuxer->OnPacket(
                        [this, token, playback_id, &sequence, &packet_error](
                            const uint8_t* data, int sample_rate, int frame_duration_ms,
                            size_t size) {
                            if (packet_error || !IsCurrent(token)) {
                                packet_error = true;
                                return;
                            }
                            while (IsCurrent(token)) {
                                {
                                    std::unique_lock<std::mutex> lock(mutex_);
                                    cv_.wait(lock, [this, token]() {
                                        return !active_ || token != token_ ||
                                               (!system_suspended_ && !user_paused_);
                                    });
                                    if (!active_ || token != token_) {
                                        packet_error = true;
                                        return;
                                    }
                                }

                                const uint32_t packet_sequence = sequence;
                                auto packet = std::make_unique<AudioStreamPacket>();
                                packet->sample_rate = sample_rate;
                                packet->frame_duration = frame_duration_ms;
                                packet->playback_id = playback_id;
                                packet->media_position_ms = packet_sequence;
                                packet->gain_percent = kMusicGainPercent;
                                packet->payload.assign(data, data + size);
                                if (!audio_service_.PushPacketToDecodeQueue(std::move(packet),
                                                                            true)) {
                                    if (!IsCurrent(token)) {
                                        packet_error = true;
                                        return;
                                    }
                                    continue;
                                }

                                {
                                    std::unique_lock<std::mutex> lock(mutex_);
                                    if (!loaded_once_) {
                                        loaded_once_ = true;
                                        loading_ = false;
                                    }
                                    error_.clear();
                                    cv_.wait(lock, [this, token, packet_sequence]() {
                                        return !active_ || token != token_ ||
                                               system_suspended_ || user_paused_ ||
                                               played_next_sequence_ > packet_sequence;
                                    });
                                    if (!active_ || token != token_) {
                                        packet_error = true;
                                        return;
                                    }
                                    if (played_next_sequence_ > packet_sequence) {
                                        ++sequence;
                                        return;
                                    }
                                }
                            }
                        });

                    std::array<char, kHttpReadBufferSize> buffer;
                    while (!packet_error && IsCurrent(token)) {
                        auto size = http->Read(buffer.data(), buffer.size());
                        if (!size) {
                            request_error = size.error().ToString();
                            break;
                        }
                        if (*size == 0) {
                            request_ok = demuxer->Finish();
                            if (!request_ok) {
                                request_error = "incomplete Ogg stream";
                            }
                            break;
                        }
                        demuxer->Process(reinterpret_cast<const uint8_t*>(buffer.data()),
                                         *size);
                        if (demuxer->HasError()) {
                            request_error = "invalid Ogg stream";
                            break;
                        }
                    }
                } else if (!status) {
                    request_error = status.error().ToString();
                } else {
                    request_error = "HTTP status " + std::to_string(*status);
                    if (*status >= 400 && *status < 500 && *status != 408 && *status != 409 &&
                        *status != 425 && *status != 429) {
                        terminal_http_status = *status;
                    }
                }
            } else {
                request_error = opened.error().ToString();
            }
            http->Close();
            http.reset();
        } else {
            request_error = "network unavailable";
        }

        if (!IsCurrent(token)) {
            break;
        }
        if (terminal_http_status != 0) {
            // Credentials or the opaque media id were rejected. Do not keep
            // retrying with stale credentials after logout, mode lock, or
            // expiry. Transient 408/409/425/429 and server/network errors still
            // retry above.
            ESP_LOGW(TAG, "background music stopped after HTTP %d", terminal_http_status);
            Stop();
            break;
        }
        if (request_ok) {
            continue;
        }
        {
            std::unique_lock<std::mutex> lock(mutex_);
            if (active_ && token == token_) {
                loading_ = !loaded_once_;
                error_ = request_error.empty() ? "music stream failed" : request_error;
                cv_.wait_for(lock, std::chrono::seconds(2),
                             [this, token]() { return !active_ || token != token_; });
            }
        }
    }
}
