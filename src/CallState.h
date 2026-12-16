#pragma once

/** Where a call or an announcement stands; only the engine changes it. */
enum class CallState {
    Idle,
    /** This app calls and waits for the kiosk's answer. */
    Calling,
    /** A kiosk calls this app. */
    Ringing,
    /** Answered, the voice link is on its way. */
    Connecting,
    InCall,
    /** A kiosk's announcement plays. */
    Listening,
    /** This app announces to kiosks. */
    Broadcasting,
};
