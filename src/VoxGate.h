#pragma once

#include <QByteArray>

#include <array>

/**
 * The voice-operated switch of one listener when this computer sends the room, as the baby
 * monitor plugin's and the Android app's: it hears every frame and says whether the listener gets
 * it. A quiet room stays silent; a sound above the threshold opens the gate, which then holds a
 * while, so a cry is not cut into pieces. The threshold is set above the room's floor, a low
 * percentile of the last minute, capped, so a long, loud cry cannot raise it out of reach. Time is
 * counted by the audio itself.
 */
class VoxGate {
public:
    static constexpr double DEFAULT_ABOVE_FLOOR_DB = 12.0;
    static constexpr double MIN_ABOVE_FLOOR_DB = 3.0;
    static constexpr double MAX_ABOVE_FLOOR_DB = 40.0;
    /** How long the gate stays open once the room is quiet again. */
    static constexpr qint64 HOLD_MS = 5000;
    static constexpr double MIN_FLOOR_DB = -80.0;
    static constexpr double MAX_FLOOR_DB = -45.0;
    static constexpr double SILENCE_DB = -90.0;

    explicit VoxGate(double aboveFloorDb = DEFAULT_ABOVE_FLOOR_DB, qint64 holdMs = HOLD_MS);

    void setAboveFloorDb(double db) { above = clampThreshold(db); }
    double aboveFloorDb() const { return above; }
    /** The smoothed level of the room, in dBFS. */
    double levelDb() const { return level; }
    /** The room's floor, in dBFS. */
    double floorDb() const { return floor; }
    /** The level at which the gate opens, in dBFS. */
    double thresholdDb() const { return floor + above; }
    bool isOpen() const { return open; }

    /** Takes one frame of 16 kHz PCM16 and says whether the gate is open after it. */
    bool feed(const QByteArray &frame);

    static double clampThreshold(double db);
    /** The RMS level of a frame of PCM16 in dBFS. */
    static double dbfs(const QByteArray &frame);

private:
    void remember(double db);

    /** Frames above the threshold before the gate opens: 240 ms, so a click does not. */
    static constexpr int OPEN_FRAMES = 3;
    static constexpr double HYSTERESIS_DB = 3.0;
    static constexpr double RELEASE_MS = 1000.0;
    /** The floor: the 10th percentile of the last minute of 80 ms frames. */
    static constexpr int FLOOR_FRAMES = 750;
    static constexpr double FLOOR_PERCENTILE = 0.1;

    double above;
    qint64 holdMs;
    double level = SILENCE_DB, floor = MIN_FLOOR_DB;
    bool open = false;
    std::array<double, FLOOR_FRAMES> history{}, sorted{};
    int filled = 0, next = 0, loud = 0;
    qint64 belowMs = 0;
};
