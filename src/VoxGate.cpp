#include "VoxGate.h"

#include <algorithm>
#include <cmath>

VoxGate::VoxGate(double aboveFloorDb, qint64 holdMs)
    : above(clampThreshold(aboveFloorDb)), holdMs(holdMs) {}

bool VoxGate::feed(const QByteArray &frame) {
    int samples = int(frame.size() / 2);
    if (samples == 0) return open;
    qint64 ms = samples * 1000LL / 16000;
    double now = dbfs(frame);
    // Fast up, slowly down: a cry shows at once, the level falls back over about a second.
    level = now >= level ? now : level + (now - level) * std::min(1.0, ms / RELEASE_MS);
    remember(now);
    double threshold = floor + above;
    if (!open) {
        // Opening counts the frames themselves: the smoothed level would carry a click on.
        loud = now > threshold ? loud + 1 : 0;
        if (loud >= OPEN_FRAMES) {
            open = true;
            belowMs = 0;
        }
    } else if (level < threshold - HYSTERESIS_DB) {
        belowMs += ms;
        if (belowMs >= holdMs) {
            open = false;
            loud = 0;
        }
    } else {
        belowMs = 0;
    }
    return open;
}

void VoxGate::remember(double db) {
    history[next] = db;
    next = (next + 1) % FLOOR_FRAMES;
    if (filled < FLOOR_FRAMES) filled++;
    std::copy(history.begin(), history.begin() + filled, sorted.begin());
    int at = std::min(int(filled * FLOOR_PERCENTILE), filled - 1);
    std::nth_element(sorted.begin(), sorted.begin() + at, sorted.begin() + filled);
    floor = std::max(MIN_FLOOR_DB, std::min(MAX_FLOOR_DB, sorted[at]));
}

double VoxGate::clampThreshold(double db) {
    if (std::isnan(db)) return DEFAULT_ABOVE_FLOOR_DB;
    return std::max(MIN_ABOVE_FLOOR_DB, std::min(MAX_ABOVE_FLOOR_DB, db));
}

double VoxGate::dbfs(const QByteArray &frame) {
    const auto *s = reinterpret_cast<const qint16 *>(frame.constData());
    int n = int(frame.size() / 2);
    double sum = 0;
    for (int i = 0; i < n; i++) sum += double(s[i]) * s[i];
    double rms = std::sqrt(sum / std::max(1, n));
    return rms < 1 ? SILENCE_DB : std::max(SILENCE_DB, 20 * std::log10(rms / 32768.0));
}
