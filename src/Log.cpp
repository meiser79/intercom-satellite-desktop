#include "Log.h"

Q_LOGGING_CATEGORY(lcApp, "intercom.app")
Q_LOGGING_CATEGORY(lcKiosks, "intercom.kiosks")
Q_LOGGING_CATEGORY(lcCall, "intercom.call")
Q_LOGGING_CATEGORY(lcRelay, "intercom.relay")

void Log::setup(bool verbose) {
    qSetMessagePattern("%{time hh:mm:ss} %{if-category}%{category}: %{endif}%{message}");
    QLoggingCategory::setFilterRules(verbose ? QStringLiteral("intercom.*.debug=false")
                                             : QStringLiteral("intercom.*.debug=false\n"
                                                              "intercom.*.info=false"));
}
