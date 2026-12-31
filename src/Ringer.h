#pragma once

#include <QObject>
#include <QSoundEffect>

/**
 * Rings for an incoming call: a two-tone ring, two seconds on and four off. Or the baby
 * monitor's alarm: three short high beeps a second, until it is stopped.
 */
class Ringer : public QObject {
    Q_OBJECT
public:
    enum class Tone { Ring, Alarm };
    explicit Ringer(QObject *parent = nullptr, Tone tone = Tone::Ring);
    void start();
    void stop();

private:
    QSoundEffect effect;
};
