#ifndef STUDY_PAGE_SINK_H
#define STUDY_PAGE_SINK_H

#include <cstdint>
#include <string>

/**
 * What a study session needs from the panel.
 *
 * Deliberately narrower than Display: a session only pushes server-rendered
 * pages and updates the timer, so a panel that supports nothing else can still
 * take part without the study layer knowing which driver it is.
 */
class StudyPageSink {
public:
    virtual ~StudyPageSink() = default;

    // `frame` is 800x480, 1bpp, row major, MSB first, 0 = black, 1 = white.
    virtual bool ShowPage(const uint8_t* frame) = 0;

    // A panel may use a faster partial waveform when consecutive server pages
    // have the same overall layout. Sinks without partial support can ignore
    // this hint and keep using ShowPage(frame).
    virtual bool ShowPage(const uint8_t* frame, bool allow_partial) {
        (void)allow_partial;
        return ShowPage(frame);
    }

    // Negative seconds hides the timer.
    virtual void SetTimer(int64_t remaining_seconds, bool running) = 0;

    // False when the panel cannot show an 800x480 rendered page at all (a small
    // TFT, for example). The session then skips the whole page download instead
    // of fetching 48 KB that would be thrown away.
    virtual bool SupportsPageDisplay() const { return true; }

    // When true, updating the timer only repaints a small window instead of the
    // whole panel, so sessions can tick once a minute without a full flash.
    virtual bool SupportsPartialRefresh() const { return false; }

    // Short ASCII status such as "3/17 Q". A panel that cannot show a rendered
    // page (for example a small TFT) uses this to tell the user what loaded.
    virtual void ShowStatus(const std::string& status) { (void)status; }
};

#endif  // STUDY_PAGE_SINK_H
