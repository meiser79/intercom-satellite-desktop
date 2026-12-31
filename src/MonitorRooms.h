#pragma once

#include <QHash>
#include <QString>

/**
 * The baby monitors announced over mDNS, as the kiosks' plugins and phones that send announce
 * them, and the Intercom Gateway for an intercom that sends away from home. A kiosk in the list
 * has its room by its name. One room can have two announcements at once, as a phone that left the
 * home network has its own until it goes and the gateway's: one at the kiosk's address counts
 * before others, and of those the latest.
 */
class MonitorRooms {
public:
    void put(const QString &service, const QString &name, const QString &host, int port) {
        rooms.insert(service, {name, host, port, ++seq});
    }

    /** The announcement went; true when that changed a room. */
    bool lost(const QString &service) { return rooms.remove(service) > 0; }

    /** The port of the room of this name for a kiosk at host, or 0 when none is announced. */
    int port(const QString &name, const QString &host) const {
        if (name.isEmpty()) return 0;
        const Room *best = nullptr, *here = nullptr;
        for (const Room &r : rooms) {
            if (r.name.compare(name, Qt::CaseInsensitive) != 0) continue;
            if (!best || r.seq > best->seq) best = &r;
            if (r.host == host && (!here || r.seq > here->seq)) here = &r;
        }
        return here ? here->port : best ? best->port : 0;
    }

private:
    struct Room {
        QString name, host;
        int port = 0;
        quint64 seq = 0;
    };
    /** By the mDNS service instance. */
    QHash<QString, Room> rooms;
    quint64 seq = 0;
};
