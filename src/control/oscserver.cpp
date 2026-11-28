#include "control/oscserver.h"

#include <QRegularExpression>
#include <QStringList>
#include <QUdpSocket>
#include <QtEndian>
#include <algorithm>
#include <cstring>

#include "control/controlobject.h"
#include "control/controlproxy.h"
#include "mixer/basetrackplayer.h"
#include "mixer/playermanager.h"
#include "moc_oscserver.cpp"
#include "track/track.h"
#include "util/cmdlineargs.h"

namespace mixxx {
namespace {

constexpr char kMasterGroup[] = "[Master]";
constexpr char kMicrophoneGroup[] = "[Microphone]";
constexpr char kMixerProfileGroup[] = "[Mixer Profile]";
constexpr char kAutoDjGroup[] = "[AutoDJ]";
constexpr char kRecordingGroup[] = "[Recording]";

int readPaddedString(const QByteArray& data, int offset, QString* pOut) {
    if (offset < 0 || offset >= data.size()) {
        return -1;
    }
    const int start = offset;
    while (offset < data.size() && data.at(offset) != '\0') {
        ++offset;
    }
    if (offset >= data.size()) {
        // Unterminated OSC string
        return -1;
    }
    *pOut = QString::fromUtf8(data.constData() + start, offset - start);
    ++offset;
    while (offset % 4 != 0) {
        ++offset;
    }
    return offset;
}

void appendPaddedString(QByteArray* pData, const QString& text) {
    pData->append(text.toUtf8());
    pData->append('\0');
    while (pData->size() % 4 != 0) {
        pData->append('\0');
    }
}

float readFloat32BE(const QByteArray& data, int offset) {
    if (offset + 4 > data.size()) {
        return 0.0f;
    }
    quint32 raw = 0;
    std::memcpy(&raw, data.constData() + offset, sizeof(raw));
    const quint32 hostVal = qFromBigEndian(raw);
    float value = 0.0f;
    static_assert(sizeof(float) == sizeof(quint32));
    std::memcpy(&value, &hostVal, sizeof(float));
    return value;
}

double readFloat64BE(const QByteArray& data, int offset) {
    if (offset + 8 > data.size()) {
        return 0.0;
    }
    quint64 raw = 0;
    std::memcpy(&raw, data.constData() + offset, sizeof(raw));
    const quint64 hostVal = qFromBigEndian(raw);
    double value = 0.0;
    static_assert(sizeof(double) == sizeof(quint64));
    std::memcpy(&value, &hostVal, sizeof(double));
    return value;
}

void appendFloat32BE(QByteArray* pData, float value) {
    quint32 hostVal = 0;
    std::memcpy(&hostVal, &value, sizeof(float));
    const quint32 beVal = qToBigEndian(hostVal);
    pData->append(reinterpret_cast<const char*>(&beVal), sizeof(beVal));
}

QString channelGroupForDeck(int deck) {
    return QStringLiteral("[Channel%1]").arg(deck);
}

QString samplerGroupForIndex(int sampler) {
    return QStringLiteral("[Sampler%1]").arg(sampler);
}

QString previewGroupForIndex(int preview) {
    return QStringLiteral("[PreviewDeck%1]").arg(preview);
}

} // namespace

OscServer::OscServer(PlayerManager* pPlayerManager,
        UserSettingsPointer pConfig,
        QObject* pParent)
        : QObject(pParent),
          m_pPlayerManager(pPlayerManager),
          m_pConfig(std::move(pConfig)),
          m_pReceiveSocket(new QUdpSocket(this)),
          m_pSendSocket(new QUdpSocket(this)),
          m_sendHost(QHostAddress::LocalHost),
          m_sendPort(static_cast<quint16>(kDefaultPortOut)),
          m_running(false) {
}

OscServer::~OscServer() {
    stop();
}

void OscServer::start() {
    if (m_running) {
        return;
    }

    const bool enabled = m_pConfig
            ? m_pConfig->getValue<bool>(ConfigKey("[Osc]", "enabled"), true)
            : true;
    const auto& args = CmdlineArgs::Instance();
    if (args.getOscDisabled()) {
        qInfo() << "OSC server disabled via --no-osc";
        return;
    }
    if (!enabled) {
        qInfo() << "OSC server disabled via [Osc],enabled";
        return;
    }

    int portIn = m_pConfig
            ? m_pConfig->getValue<int>(ConfigKey("[Osc]", "port_in"), kDefaultPortIn)
            : kDefaultPortIn;
    if (args.getOscPortInSet()) {
        portIn = args.getOscPortIn();
    }
    int portOut = m_pConfig
            ? m_pConfig->getValue<int>(ConfigKey("[Osc]", "port_out"), kDefaultPortOut)
            : kDefaultPortOut;
    if (args.getOscPortOutSet()) {
        portOut = args.getOscPortOut();
    }
    m_sendPort = static_cast<quint16>(std::clamp(portOut, 1, 65535));

    if (m_pConfig) {
        const QString hostOut = m_pConfig->getValueString(ConfigKey("[Osc]", "host_out"));
        if (!hostOut.isEmpty()) {
            m_sendHost = QHostAddress(hostOut);
        }
    }
    if (args.getOscHostOutSet() && !args.getOscHostOut().isEmpty()) {
        m_sendHost = QHostAddress(args.getOscHostOut());
    }

    if (!m_pReceiveSocket->bind(
                QHostAddress::LocalHost,
                static_cast<quint16>(std::clamp(portIn, 1, 65535)))) {
        qWarning() << "OSC server failed to bind 127.0.0.1:" << portIn
                   << m_pReceiveSocket->errorString();
        return;
    }

    connect(m_pReceiveSocket,
            &QUdpSocket::readyRead,
            this,
            &OscServer::slotReadPendingDatagrams);

    setupSubscriptions();
    m_running = true;
    qInfo().noquote() << QStringLiteral("OSC server listening on 127.0.0.1:%1, feedback to %2:%3")
                                 .arg(portIn)
                                 .arg(m_sendHost.toString())
                                 .arg(m_sendPort);
}

void OscServer::stop() {
    if (!m_running) {
        return;
    }
    m_subscriptions.clear();
    disconnect(m_pReceiveSocket,
            &QUdpSocket::readyRead,
            this,
            &OscServer::slotReadPendingDatagrams);
    m_pReceiveSocket->close();
    m_running = false;
}

bool OscServer::decodeMessage(
        const QByteArray& datagram, QString* pAddress, QVector<QVariant>* pArgs) {
    if (datagram.size() < 4 || pAddress == nullptr || pArgs == nullptr) {
        return false;
    }

    pAddress->clear();
    pArgs->clear();

    int offset = 0;
    offset = readPaddedString(datagram, offset, pAddress);
    if (offset < 0 || !pAddress->startsWith('/')) {
        return false;
    }
    if (offset >= datagram.size()) {
        return true;
    }

    QString typeTags;
    offset = readPaddedString(datagram, offset, &typeTags);
    if (offset < 0 || !typeTags.startsWith(',')) {
        return false;
    }

    for (int i = 1; i < typeTags.size(); ++i) {
        const char tag = typeTags.at(i).toLatin1();
        if (tag == 'f') {
            if (offset + 4 > datagram.size()) {
                return false;
            }
            pArgs->append(static_cast<double>(readFloat32BE(datagram, offset)));
            offset += 4;
        } else if (tag == 'd') {
            if (offset + 8 > datagram.size()) {
                return false;
            }
            pArgs->append(readFloat64BE(datagram, offset));
            offset += 8;
        } else if (tag == 'i') {
            if (offset + 4 > datagram.size()) {
                return false;
            }
            quint32 raw = 0;
            std::memcpy(&raw, datagram.constData() + offset, sizeof(raw));
            const qint32 value = static_cast<qint32>(qFromBigEndian(raw));
            pArgs->append(value);
            offset += 4;
        } else if (tag == 's') {
            QString str;
            offset = readPaddedString(datagram, offset, &str);
            if (offset < 0) {
                return false;
            }
            pArgs->append(str);
        } else if (tag == 'T') {
            pArgs->append(true);
        } else if (tag == 'F') {
            pArgs->append(false);
        } else {
            return false;
        }
    }
    return true;
}

QByteArray OscServer::encodeFloatMessage(const QString& address, float value) {
    QByteArray data;
    appendPaddedString(&data, address);
    appendPaddedString(&data, QStringLiteral(",f"));
    appendFloat32BE(&data, value);
    return data;
}

void OscServer::sendFloat(const QString& address, float value) {
    const QByteArray payload = encodeFloatMessage(address, value);
    m_pSendSocket->writeDatagram(payload, m_sendHost, m_sendPort);
}

bool OscServer::addressToConfigKey(const QString& address, ConfigKey* pKey) const {
    if (pKey == nullptr) {
        return false;
    }
    const QStringList parts = address.split('/', Qt::SkipEmptyParts);
    if (parts.isEmpty()) {
        return false;
    }

    // Generic escape hatch: /co/<group>/<item>
    if (parts.at(0) == QStringLiteral("co") && parts.size() >= 3) {
        QString group = parts.at(1);
        if (!group.startsWith('[')) {
            group = QStringLiteral("[%1]").arg(group);
        }
        const QString item = parts.mid(2).join('/');
        *pKey = ConfigKey(group, item);
        return true;
    }

    if (parts.at(0) == QStringLiteral("deck") && parts.size() >= 3) {
        bool ok = false;
        const int deck = parts.at(1).toInt(&ok);
        if (!ok || deck < 1) {
            return false;
        }
        const QString group = channelGroupForDeck(deck);
        QString item = parts.at(2);

        static const QRegularExpression beatloopBare(QStringLiteral(R"(^beatloop_(\d+(?:\.\d+)?)$)"));
        const QRegularExpressionMatch m = beatloopBare.match(item);
        if (m.hasMatch()) {
            const ConfigKey activateKey(group, QStringLiteral("beatloop_%1_activate").arg(m.captured(1)));
            if (ControlObject::exists(activateKey)) {
                *pKey = activateKey;
                return true;
            }
        }
        *pKey = ConfigKey(group, item);
        return true;
    }

    if (parts.at(0) == QStringLiteral("sampler") && parts.size() >= 3) {
        bool ok = false;
        const int sampler = parts.at(1).toInt(&ok);
        if (!ok || sampler < 1) {
            return false;
        }
        *pKey = ConfigKey(samplerGroupForIndex(sampler), parts.at(2));
        return true;
    }

    if (parts.at(0) == QStringLiteral("preview") && parts.size() >= 3) {
        bool ok = false;
        const int preview = parts.at(1).toInt(&ok);
        if (!ok || preview < 1) {
            return false;
        }
        *pKey = ConfigKey(previewGroupForIndex(preview), parts.at(2));
        return true;
    }

    if (parts.at(0) == QStringLiteral("crossfader")) {
        if (parts.size() >= 2 && parts.at(1) == QStringLiteral("curve")) {
            *pKey = ConfigKey(kMixerProfileGroup, QStringLiteral("xFaderCurve"));
        } else {
            *pKey = ConfigKey(kMasterGroup, QStringLiteral("crossfader"));
        }
        return true;
    }

    if (parts.at(0) == QStringLiteral("talkover")) {
        *pKey = ConfigKey(kMicrophoneGroup, QStringLiteral("talkover"));
        return true;
    }

    if (parts.size() >= 2 && parts.at(0) == QStringLiteral("microphone") &&
            parts.at(1) == QStringLiteral("gain")) {
        *pKey = ConfigKey(kMicrophoneGroup, QStringLiteral("pregain"));
        return true;
    }

    if (parts.at(0) == QStringLiteral("AutoDJ") && parts.size() >= 2) {
        *pKey = ConfigKey(kAutoDjGroup, parts.at(1));
        return true;
    }

    if (parts.at(0) == QStringLiteral("Recording") && parts.size() >= 2) {
        *pKey = ConfigKey(kRecordingGroup, parts.at(1));
        return true;
    }

    if (parts.at(0) == QStringLiteral("recording")) {
        *pKey = ConfigKey(kRecordingGroup, QStringLiteral("toggle_recording"));
        return true;
    }

    if ((parts.at(0).startsWith(QStringLiteral("EffectRack")) ||
                parts.at(0).startsWith(QStringLiteral("QuickEffectRack"))) &&
            parts.size() >= 2) {
        *pKey = ConfigKey(QStringLiteral("[%1]").arg(parts.at(0)), parts.at(1));
        return true;
    }

    return false;
}

QString OscServer::configKeyToAddress(const ConfigKey& key) const {
    static const QRegularExpression channelPattern(QStringLiteral(R"(^\[Channel(\d+)\]$)"));
    const QRegularExpressionMatch match = channelPattern.match(key.group);
    if (match.hasMatch()) {
        return QStringLiteral("/deck/%1/%2").arg(match.captured(1), key.item);
    }
    if (key.group == QLatin1String(kMasterGroup) && key.item == QLatin1String("crossfader")) {
        return QStringLiteral("/crossfader");
    }
    if (key.group == QLatin1String(kMicrophoneGroup) && key.item == QLatin1String("pregain")) {
        return QStringLiteral("/microphone/gain");
    }
    if (key.group == QLatin1String(kMicrophoneGroup) && key.item == QLatin1String("talkover")) {
        return QStringLiteral("/talkover");
    }
    if (key.group.startsWith('[') && key.group.endsWith(']')) {
        const QString bareGroup = key.group.mid(1, key.group.size() - 2);
        return QStringLiteral("/%1/%2").arg(bareGroup, key.item);
    }
    return QString();
}

void OscServer::setupSubscriptions() {
    m_subscriptions.clear();

    static const char* kDeckItems[] = {
            "play",
            "bpm",
            "rate",
            "volume",
            "pregain",
            "sync_enabled",
            "sync_leader",
            "loop_enabled",
            "keylock",
            "quantize",
            "pfl",
            "filterHigh",
            "filterMid",
            "filterLow",
            "playposition",
            "track_samples",
            "track_samplerate",
    };

    for (int deck = 1; deck <= 4; ++deck) {
        for (const char* item : kDeckItems) {
            const ConfigKey key(channelGroupForDeck(deck), QString::fromLatin1(item));
            const QString address = configKeyToAddress(key);
            if (!address.isEmpty()) {
                subscribeOutbound(key, address);
            }
        }
    }

    subscribeOutbound(ConfigKey(kMasterGroup, QStringLiteral("crossfader")),
            QStringLiteral("/crossfader"));
    subscribeOutbound(ConfigKey(kAutoDjGroup, QStringLiteral("enabled")),
            QStringLiteral("/AutoDJ/enabled"));
    subscribeOutbound(ConfigKey(kRecordingGroup, QStringLiteral("status")),
            QStringLiteral("/Recording/status"));
}

void OscServer::subscribeOutbound(const ConfigKey& key, const QString& outboundAddress) {
    Subscription subscription;
    subscription.pProxy = std::make_unique<ControlProxy>(
            key, this, ControlFlag::AllowMissingOrInvalid);
    if (!subscription.pProxy->valid()) {
        return;
    }
    subscription.outboundAddress = outboundAddress;
    subscription.pProxy->connectValueChanged(
            this,
            [this, outboundAddress](double value) {
                sendFloat(outboundAddress, static_cast<float>(value));
            },
            Qt::QueuedConnection);
    m_subscriptions.push_back(std::move(subscription));
}

void OscServer::handleMessage(const QString& address, const QVector<QVariant>& args) {
    if (address == QStringLiteral("/mixxxxx/ping")) {
        sendFloat(QStringLiteral("/mixxxxx/pong"), 1.0f);
        return;
    }

    const QStringList parts = address.split('/', Qt::SkipEmptyParts);
    if (parts.size() >= 3 && parts.at(2) == QStringLiteral("LoadTrack")) {
        bool ok = false;
        const int idx = parts.at(1).toInt(&ok);
        if (ok && idx >= 1 && !args.isEmpty() && m_pPlayerManager != nullptr) {
            const QString path = args.first().toString();
            if (!path.isEmpty()) {
                if (parts.at(0) == QStringLiteral("deck")) {
                    m_pPlayerManager->slotLoadToDeck(path, idx);
                } else if (parts.at(0) == QStringLiteral("sampler")) {
                    m_pPlayerManager->slotLoadToSampler(path, idx);
                } else if (parts.at(0) == QStringLiteral("preview")) {
                    m_pPlayerManager->slotLoadToPreviewDeck(path, idx);
                }
            }
        }
        return;
    }

    if (parts.size() == 3 && parts.at(0) == QStringLiteral("deck")) {
        bool ok = false;
        const int deck = parts.at(1).toInt(&ok);
        if (ok && deck >= 1) {
            const QString group = channelGroupForDeck(deck);
            if (parts.at(2) == QStringLiteral("play_toggle")) {
                const ConfigKey playKey(group, QStringLiteral("play"));
                if (ControlObject::exists(playKey)) {
                    const double cur = ControlObject::get(playKey);
                    ControlObject::set(playKey, cur > 0.0 ? 0.0 : 1.0);
                }
                return;
            }
            if (parts.at(2) == QStringLiteral("seek") && !args.isEmpty() &&
                    m_pPlayerManager != nullptr) {
                const double seconds = args.first().toDouble();
                BaseTrackPlayer* pPlayer = m_pPlayerManager->getPlayer(group);
                const TrackPointer pTrack = pPlayer ? pPlayer->getLoadedTrack() : TrackPointer();
                if (pTrack && pTrack->getDuration() > 0.0) {
                    const double norm = std::clamp(seconds / pTrack->getDuration(), 0.0, 1.0);
                    const ConfigKey posKey(group, QStringLiteral("playposition"));
                    if (ControlObject::exists(posKey)) {
                        ControlObject::set(posKey, norm);
                    }
                }
                return;
            }
        }
    }

    ConfigKey key;
    if (!addressToConfigKey(address, &key)) {
        qDebug() << "OSC: unmapped address" << address;
        return;
    }

    if (args.isEmpty()) {
        return;
    }

    const QVariant& arg = args.first();
    if (arg.typeId() == QMetaType::QString) {
        qDebug() << "OSC: string argument ignored for" << address;
        return;
    }

    if (!ControlObject::exists(key)) {
        qDebug() << "OSC: missing ControlObject" << key.group << key.item;
        return;
    }

    ControlObject::set(key, arg.toDouble());
}

void OscServer::slotReadPendingDatagrams() {
    while (m_pReceiveSocket->hasPendingDatagrams()) {
        QByteArray datagram;
        datagram.resize(static_cast<int>(m_pReceiveSocket->pendingDatagramSize()));
        m_pReceiveSocket->readDatagram(datagram.data(), datagram.size());

        QString address;
        QVector<QVariant> args;
        if (!decodeMessage(datagram, &address, &args)) {
            qWarning() << "OSC: failed to decode datagram";
            continue;
        }
        handleMessage(address, args);
    }
}

} // namespace mixxx
