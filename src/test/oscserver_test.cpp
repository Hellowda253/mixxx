#include <gtest/gtest.h>

#include <QByteArray>
#include <QString>
#include <QVariant>
#include <QVector>
#include <cstring>

#include "control/localapiserver.h"
#include "control/oscserver.h"
#include "test/mixxxtest.h"

namespace {

class OscAndApiServerTest : public MixxxTest {
};

TEST_F(OscAndApiServerTest, EncodeDecodeFloatRoundTrip) {
    const QByteArray packet = mixxx::OscServer::encodeFloatMessage(
            QStringLiteral("/deck/1/volume"), 0.75f);

    QString address;
    QVector<QVariant> args;
    ASSERT_TRUE(mixxx::OscServer::decodeMessage(packet, &address, &args));
    EXPECT_EQ(address, QStringLiteral("/deck/1/volume"));
    ASSERT_EQ(args.size(), 1);
    EXPECT_NEAR(args.at(0).toDouble(), 0.75, 1e-5);
}

TEST_F(OscAndApiServerTest, DecodeStringAndIntMessage) {
    QByteArray packet;
    // "/deck/1/LoadTrack\0\0\0" (20 bytes)
    packet.append("/deck/1/LoadTrack");
    packet.append('\0');
    packet.append('\0');
    packet.append('\0');
    // ",si\0" (4 bytes)
    packet.append(",si");
    packet.append('\0');
    // "song.mp3\0\0\0\0" (12 bytes)
    packet.append("song.mp3");
    packet.append('\0');
    packet.append('\0');
    packet.append('\0');
    packet.append('\0');
    // int32 big-endian = 42
    packet.append('\x00');
    packet.append('\x00');
    packet.append('\x00');
    packet.append('\x2a');

    QString address;
    QVector<QVariant> args;
    ASSERT_TRUE(mixxx::OscServer::decodeMessage(packet, &address, &args));
    EXPECT_EQ(address, QStringLiteral("/deck/1/LoadTrack"));
    ASSERT_EQ(args.size(), 2);
    EXPECT_EQ(args.at(0).toString(), QStringLiteral("song.mp3"));
    EXPECT_EQ(args.at(1).toInt(), 42);
}

TEST_F(OscAndApiServerTest, RejectInvalidOscDatagram) {
    QString address;
    QVector<QVariant> args;
    EXPECT_FALSE(mixxx::OscServer::decodeMessage(QByteArray("bad"), &address, &args));
    EXPECT_FALSE(mixxx::OscServer::decodeMessage(QByteArray("no_slash\0\0\0\0", 12), &address, &args));
}

TEST_F(OscAndApiServerTest, ExtractHttpRequestGetAndPost) {
    QByteArray buf =
            "GET /state?verbose=1 HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n"
            "POST /control HTTP/1.1\r\nConnection: close\r\nContent-Length: 13\r\n\r\n{\"play\":true}";

    mixxx::LocalApiServer::HttpRequest req1;
    bool tooLarge = false;
    ASSERT_TRUE(mixxx::LocalApiServer::tryExtractHttpRequest(&buf, &req1, &tooLarge));
    EXPECT_FALSE(tooLarge);
    EXPECT_TRUE(req1.keepAlive);
    EXPECT_EQ(req1.method, QStringLiteral("GET"));
    EXPECT_EQ(req1.path, QStringLiteral("/state"));
    EXPECT_EQ(req1.query, QStringLiteral("verbose=1"));
    EXPECT_TRUE(req1.body.isEmpty());

    mixxx::LocalApiServer::HttpRequest req2;
    ASSERT_TRUE(mixxx::LocalApiServer::tryExtractHttpRequest(&buf, &req2, &tooLarge));
    EXPECT_FALSE(tooLarge);
    EXPECT_FALSE(req2.keepAlive);
    EXPECT_EQ(req2.method, QStringLiteral("POST"));
    EXPECT_EQ(req2.path, QStringLiteral("/control"));
    EXPECT_EQ(req2.body, QByteArray("{\"play\":true}"));
    EXPECT_TRUE(buf.isEmpty());
}

} // namespace
