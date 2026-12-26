#ifndef STUDY_CLIENT_H
#define STUDY_CLIENT_H

#include <cstdint>
#include <string>
#include <vector>

/**
 * One item of the review queue served by the study backend (192.168.1.66:3000).
 *
 * The live backend returns {id, index, hasPhoto, partCount, kp}; the older
 * contract in docs/ used {seq, subject, title, questionUrl, answerUrl}. Both
 * shapes are accepted: missing URLs fall back to /api/eink/page?id=&mode=.
 */
struct StudyItem {
    std::string id;
    int seq = 0;
    std::string etag;
    std::string subject;  // math / chinese / english, may be empty
    std::string title;    // knowledge point (kp), may be empty
    bool has_photo = false;
    int part_count = 1;
    std::string question_url;
    std::string answer_url;

    std::string UrlFor(const std::string& mode) const;
};

struct StudyQueue {
    std::vector<StudyItem> items;
    std::string updated_at;
};

/** One dictation entry from /api/vocab/dictation. */
struct DictationItem {
    int item_id = 0;
    std::string subject;    // chinese / english
    std::string prompt;     // 语文: 拼音; 英语: 中文释义
    std::string list_type;  // 会写 / 词语 / 单词
};

struct M1PairingClaim {
    std::string claim_id;
    std::string poll_secret;
    std::string expires_at;
};

struct M1PageResponseMetadata {
    std::string etag;
    std::string layout_version;
    std::string page_type;
    uint64_t expires_at = 0;
    uint64_t cache_epoch = 0;
};

/**
 * HTTP access to the study backend.
 *
 * The backend contract lives in docs/study-device-design_zh.md. Nothing here
 * blocks the caller's task beyond the configured HTTP timeout, and every method
 * is safe to call from the study worker task.
 */
class StudyClient {
public:
    static StudyClient& GetInstance();

    // Persisted in NVS; falls back to the build-time default.
    void SetBaseUrl(const std::string& base_url);
    std::string base_url() const;

    // GET /api/eink/queue?limit=N
    bool FetchQueue(int limit, StudyQueue& out, std::string& error);

    // GET `path_or_url` into `frame`, which must hold kPageBytes.
    // Returns 1 when a page was fetched, 0 when the backend answered 304 (the
    // caller's buffer still holds the same content) and -1 on failure.
    // On 200 the response ETag (as sent, quotes included) is stored in
    // `response_etag` so the next identical request can be conditional.
    int FetchPage(const std::string& path_or_url, const std::string& etag, uint8_t* frame,
                  std::string& response_etag, std::string& error);

    // Absolute URL of the pre-generated dictation audio, empty when unknown.
    std::string AudioUrl(const std::string& id, const std::string& subject) const;

    // GET /api/vocab/dictation?subject=..&scope=new|review
    bool FetchDictation(const std::string& subject, const std::string& scope, int limit,
                        std::vector<DictationItem>& out, std::string& error);

    // OGG audio for one dictation item: /api/eink/audio?subject=..&id=..
    std::string DictationAudioUrl(const std::string& subject, int item_id) const;

    // M1 Agent proxy. Return values:
    //   1 = a new 48,000-byte page was loaded into `frame`
    //   0 = 304 for the same cached page; `frame` and ETag remain unchanged
    //  -1 = malformed response or transport error
    //  -2 = page is stale (409)
    //  -3 = page expired (410)
    //  -4 = missing/invalid device credentials or 401/403
    //  -5 = transient service unavailable (429/5xx)
    // Only result 1 permits a new page to reach the panel.
    int FetchM1Page(const std::string& page_id, const std::string& etag, uint8_t* frame,
                    M1PageResponseMetadata& response_metadata, std::string& error,
                    const std::string& text_scale = "default");
    // Server-rendered home dashboard, proxied by Agent with device auth.
    int FetchM1Home(const std::string& etag, uint8_t* frame, std::string& response_etag,
                    std::string& error);
    std::string M1AudioUrl(const std::string& audio_id, const std::string& rate) const;
    // Authenticated shared-music proxy URL for an opaque media id. Empty when
    // credentials are unavailable or the id is malformed.
    std::string M1MediaUrl(const std::string& media_id) const;

    // Device-initiated, parent-approved pairing through the public Agent proxy.
    bool CreateM1PairingClaim(M1PairingClaim& out, std::string& error);
    int FetchM1PairingPage(const M1PairingClaim& claim, uint8_t* frame, std::string& error);
    // Returns 0 while waiting for a parent, 1 after credentials are issued,
    // and a negative value for transport/server errors.
    int PollM1PairingClaim(const M1PairingClaim& claim, std::string& device_id,
                           std::string& device_token, std::string& error);

    static constexpr int kPageWidth = 800;
    static constexpr int kPageHeight = 480;
    static constexpr int kPageBytes = kPageWidth * kPageHeight / 8;  // 48000

private:
    StudyClient() = default;

    std::string Resolve(const std::string& path) const;
    std::string LoadBaseUrl() const;
    int FetchM1Frame(const std::string& resource_path, const std::string& etag, uint8_t* frame,
                     std::string* response_etag, M1PageResponseMetadata* response_metadata,
                     bool require_page_metadata, std::string& error);

    mutable std::string base_url_;
};

#endif  // STUDY_CLIENT_H
