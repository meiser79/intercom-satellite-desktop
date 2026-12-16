#pragma once

#include <QByteArray>
#include <QLatin1StringView>

/**
 * ITU-T G.722 at 64 kbit/s, as the gateway codes it (src/audio/g722.go there) and the Android app
 * (G722.kt): 16 kHz PCM16 split by a QMF into a low and a high band, each coded with sub-band
 * ADPCM. One byte carries two samples, so the relay's audio takes 64 instead of 256 kbit/s. The
 * gateway turns it into PCM for the kiosk.
 */
namespace G722 {
/**
 * The WebSocket subprotocol that agrees on it: offered on an audio socket, taken in the answer,
 * as the gateway does with the kiosk's sockets it codes (docs/Relay.md in the gateway).
 */
inline constexpr QLatin1StringView PROTOCOL("intercom-g722");

/** The adaptive predictor and quantizer scale of one band. */
struct Band {
    explicit Band(int det) : det(det) {}
    int det, s = 0, sp = 0, sz = 0, nb = 0;
    int r[3] = {}, a[3] = {}, ap[3] = {}, p[3] = {};
    int d[7] = {}, b[7] = {}, bp[7] = {}, sg[7] = {};

    void update(int dq);
    void scaleLow(int ril);
    void scaleHigh(int ihigh);
};

/** Codes 16 kHz PCM16 little endian; keeps its state across frames, one per socket. */
class Encoder {
public:
    /** One byte per two samples; an odd sample is kept for the next frame. */
    QByteArray encode(const QByteArray &pcm);

private:
    char pair(int s0, int s1);
    int x[24] = {};
    Band lo{32}, hi{8};
    int held = 0;
    bool odd = false;
};

/** Turns G.722 back into 16 kHz PCM16 little endian; keeps its state, one per socket. */
class Decoder {
public:
    /** Two samples per byte. */
    QByteArray decode(const QByteArray &g722);

private:
    int x[24] = {};
    Band lo{32}, hi{8};
};
}  // namespace G722
