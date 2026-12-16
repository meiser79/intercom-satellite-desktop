#include <QTest>

#include "../src/VideoRate.h"

/** The bitrate follows the link as in the Android app's VideoLinkTest. */
class VideoRateTest : public QObject {
    Q_OBJECT
private slots:
    void dropsTakeTheBitrateDownAndCleanSecondsUp() {
        VideoRate rate(1'000'000);
        rate.frame(false, 0);
        QCOMPARE(rate.frame(true, 1000), 700'000);
        QCOMPARE(rate.frame(true, 2000), 490'000);
        // Three clean seconds take it up by a fifth.
        QCOMPARE(rate.frame(false, 3000), 0);
        QCOMPARE(rate.frame(false, 4000), 0);
        QCOMPARE(rate.frame(false, 5000), 588'000);
        QCOMPARE(rate.low(), 490'000);
    }

    void theBitrateStaysBetweenTheLowestAndTheQualitys() {
        VideoRate rate(500'000);
        rate.frame(false, 0);
        for (int s = 1; s <= 10; s++) rate.frame(true, s * 1000);
        QCOMPARE(rate.rate(), VideoRate::LOWEST);
        for (int s = 11; s <= 60; s++) rate.frame(false, s * 1000);
        QCOMPARE(rate.rate(), 500'000);
    }
};

QTEST_GUILESS_MAIN(VideoRateTest)
#include "video_rate_test.moc"
