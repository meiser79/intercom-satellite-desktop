#pragma once

#include <QString>
#include <QtGlobal>

#include <algorithm>

/** Size, frame rate and bitrate of a video quality, as the Android app has them. */
struct VideoQuality {
    int width, height, fps, bitrate;

    static VideoQuality of(const QString &name) {
        if (name == "low") return {640, 480, 15, 500'000};
        if (name == "high") return {1280, 720, 30, 2'500'000};
        return {640, 480, 24, 1'000'000};
    }
};

/**
 * The bitrate the encoder sends at, adapted to what the link carries, as in the Android app. A
 * link that drops frames (VideoLink) has more on its way than arrives: each second with a drop
 * takes the rate down by 30 %, to LOWEST at most, so the picture stays fluid and gets only as soft
 * as it must. Each CLEAN_MS without one take it up by 20 % again, to the chosen quality's. On the
 * home network nothing drops and the rate stays where it is.
 */
class VideoRate {
public:
    static constexpr int LOWEST = 150'000;
    static constexpr qint64 WINDOW_MS = 1000, CLEAN_MS = 3000;

    explicit VideoRate(int highest = 1'000'000, int lowest = LOWEST)
        : highest(highest), lowest(std::min(lowest, highest)), current(highest), lowestSeen(highest) {}

    /** The rate now, in bit/s. */
    int rate() const { return current; }
    /** The lowest rate this call came down to, for the log. */
    int low() const { return lowestSeen; }

    /** Notes one frame, sent or dropped, at now ms; returns the new rate when it changes, else 0. */
    int frame(bool dropped, qint64 now) {
        if (windowStart < 0) windowStart = cleanSince = now;
        if (dropped) dropsInWindow = true;
        if (now - windowStart < WINDOW_MS) return 0;
        int old = current;
        if (dropsInWindow) {
            current = std::max(lowest, current * 7 / 10);
            cleanSince = now;
        } else if (now - cleanSince >= CLEAN_MS && current < highest) {
            current = std::min(highest, current * 12 / 10);
            cleanSince = now;
        }
        windowStart = now;
        dropsInWindow = false;
        lowestSeen = std::min(lowestSeen, current);
        return current != old ? current : 0;
    }

private:
    int highest, lowest, current, lowestSeen;
    qint64 windowStart = -1, cleanSince = 0;
    bool dropsInWindow = false;
};
