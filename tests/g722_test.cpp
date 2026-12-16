#include <QCryptographicHash>
#include <QTest>

#include <cmath>

#include "../src/G722.h"

/** The same vectors as the Android app's G722Test, made with the gateway's Go code. */
class G722Test : public QObject {
    Q_OBJECT
private slots:
    void codesAsTheGatewayDoes() {
        QByteArray pcm;
        for (int i = 0; i < 3200; i++) {
            int v = int(8000 * std::sin(i * 2 * M_PI * 440 / 16000) +
                        3000 * std::sin(i * 2 * M_PI * 3100 / 16000));
            pcm.append(char(v & 0xff)).append(char((v >> 8) & 0xff));
        }
        G722::Encoder encoder;
        QByteArray code;
        for (qsizetype at = 0; at < pcm.size(); at += 2560) code += encoder.encode(pcm.mid(at, 2560));
        QCOMPARE(code.size(), 1600);
        QCOMPARE(QCryptographicHash::hash(code, QCryptographicHash::Sha256).toHex(),
                 QByteArray("12fc81c40eb814d4cc8fe0ca3396e07d09f56574d688264e9983ccb297b1e83f"));
        G722::Decoder decoder;
        QByteArray back = decoder.decode(code);
        QCOMPARE(back.size(), 6400);
        QCOMPARE(QCryptographicHash::hash(back, QCryptographicHash::Sha256).toHex(),
                 QByteArray("7fe0163146c31e5ebf2be32f01c911f3a59afd3a0ce61d062f3b2af8a66ff817"));
    }

    /** An odd sample waits for the next frame. */
    void keepsAnOddSampleForTheNextFrame() {
        QByteArray pcm;
        for (int i = 0; i < 3200; i++) pcm.append(char(i * 7)).append(char(i >> 4));
        QByteArray whole = G722::Encoder().encode(pcm);
        G722::Encoder encoder;
        QByteArray split = encoder.encode(pcm.left(6));
        split += encoder.encode(pcm.mid(6));
        QCOMPARE(split, whole);
    }
};

QTEST_GUILESS_MAIN(G722Test)
#include "g722_test.moc"
