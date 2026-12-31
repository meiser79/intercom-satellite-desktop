#pragma once

#include <QLoggingCategory>

/*
 * What the app writes to the console, by category. Warnings, when something fails, always show;
 * what goes on (info) shows with --verbose, or with QT_LOGGING_RULES, e.g.
 * QT_LOGGING_RULES="intercom.relay.info=true".
 */

/** Starting and stopping the intercom: its ports, mDNS, sound and camera. */
Q_DECLARE_LOGGING_CATEGORY(lcApp)
/** The kiosks: found, added, removed, and their state as each check finds it. */
Q_DECLARE_LOGGING_CATEGORY(lcKiosks)
/** Calls and announcements, both ways, from start to end. */
Q_DECLARE_LOGGING_CATEGORY(lcCall)
/** The relay through Home Assistant for calls away from home. */
Q_DECLARE_LOGGING_CATEGORY(lcRelay)
/** Listening to a room as a baby monitor, and sending this computer's. */
Q_DECLARE_LOGGING_CATEGORY(lcMonitor)

namespace Log {
/** The format of the lines and which show; QT_LOGGING_RULES and QT_MESSAGE_PATTERN win. */
void setup(bool verbose);
}  // namespace Log
