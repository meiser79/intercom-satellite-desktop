#pragma once

#include <QDialog>

class Config;
class Engine;
class QLabel;
class Relay;
class QComboBox;
class QDialogButtonBox;
class QLineEdit;
class QSpinBox;
class Switch;

/** Name, key and how calls behave; the intercom restarts when name, key, port or TLS change. */
class SettingsDialog : public QDialog {
    Q_OBJECT
public:
    /** engine, when running, shows how the relay is doing. */
    SettingsDialog(Config &config, const Engine *engine = nullptr, QWidget *parent = nullptr);
    /** Saves; true when the intercom must restart for the change. */
    bool save();
    /** After save(): whether the relay settings changed, so the relay starts again. */
    bool relayChanged() const { return relayEdited; }

    /** What the relay is doing, for the user. */
    static QString relayStatus(const Relay *relay, bool on);

private:
    void validate();
    void showRelay();

    Config &config;
    const Engine *engine;
    QLineEdit *name, *key, *relayUrl, *relayToken, *relaySlug;
    QLabel *relayState;
    Switch *relay;
    QString shownSlug;
    bool relayEdited = false;
    QSpinBox *port;
    Switch *tls, *video, *announcements, *pushToTalk, *startHidden;
    QComboBox *camera, *quality;
    QDialogButtonBox *buttons;
};
