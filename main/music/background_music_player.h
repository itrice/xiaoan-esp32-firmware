#ifndef BACKGROUND_MUSIC_PLAYER_H_
#define BACKGROUND_MUSIC_PLAYER_H_

#include <cstdint>
#include <condition_variable>
#include <mutex>
#include <string>

#include "audio_service.h"

class BackgroundMusicPlayer {
public:
    struct Status {
        std::string state;
        std::string url;
        std::string title;
        std::string error;
    };

    static constexpr uint32_t kPlaybackIdFlag = 0x80000000u;

    explicit BackgroundMusicPlayer(AudioService& audio_service);
    ~BackgroundMusicPlayer();

    bool Play(std::string url, std::string title);
    bool PlayWithAuth(std::string url, std::string title, std::string device_id,
                      std::string authorization);
    void Stop();
    void Pause();
    void Resume();
    void SuspendForSystem();
    void ResumeAfterSystem();
    void OnPlaybackProgress(uint32_t playback_id, uint32_t media_position_ms);
    Status GetStatus() const;

    static bool IsMusicPlaybackId(uint32_t playback_id) {
        return (playback_id & kPlaybackIdFlag) != 0;
    }

private:
    struct StartParams {
        BackgroundMusicPlayer* player;
        uint32_t token;
        uint32_t playback_id;
    };

    AudioService& audio_service_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::string url_;
    std::string title_;
    std::string device_id_;
    std::string authorization_;
    std::string error_;
    uint32_t token_ = 0;
    uint32_t playback_id_ = 0;
    uint32_t played_next_sequence_ = 0;
    bool active_ = false;
    bool loading_ = true;
    bool loaded_once_ = false;
    bool user_paused_ = false;
    bool system_suspended_ = false;

    static void WorkerEntry(void* arg);
    void WorkerTask(uint32_t token, uint32_t playback_id);
    bool IsCurrent(uint32_t token) const;
    bool Start(std::string url, std::string title, std::string device_id,
               std::string authorization);
};

#endif  // BACKGROUND_MUSIC_PLAYER_H_
