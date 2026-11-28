#include "control/localapiserver.h"

#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QTcpServer>
#include <QTcpSocket>
#include <QUrlQuery>
#include <algorithm>

#include "control/controlobject.h"
#include "effects/chains/quickeffectchain.h"
#include "effects/effectchain.h"
#include "effects/effectsmanager.h"
#include "effects/presets/effectchainpreset.h"
#include "effects/presets/effectchainpresetmanager.h"
#include "library/dao/playlistdao.h"
#include "library/library.h"
#include "library/trackcollection.h"
#include "library/trackcollectionmanager.h"
#include "mixer/basetrackplayer.h"
#include "mixer/playermanager.h"
#include "moc_localapiserver.cpp"
#include "preferences/configobject.h"
#include "recording/recordingmanager.h"
#include "track/track.h"
#include "track/trackid.h"
#include "util/cmdlineargs.h"

namespace mixxx {
namespace {

bool readControlIfExists(const QString& group, const QString& item, double* pOut) {
    const ConfigKey key(group, item);
    if (!ControlObject::exists(key)) {
        return false;
    }
    *pOut = ControlObject::get(key);
    return true;
}

void insertControlIfExists(QJsonObject* pObj,
        const QString& group,
        const QString& item,
        const QString& fieldName = QString()) {
    double val = 0.0;
    if (readControlIfExists(group, item, &val)) {
        pObj->insert(fieldName.isEmpty() ? item : fieldName, val);
    }
}

QByteArray statusTextForCode(int code) {
    switch (code) {
    case 200:
        return "OK";
    case 400:
        return "Bad Request";
    case 404:
        return "Not Found";
    case 413:
        return "Payload Too Large";
    case 500:
        return "Internal Server Error";
    default:
        return "OK";
    }
}

QString resolveTargetGroup(const QJsonObject& body) {
    if (body.contains("group")) {
        QString g = body.value("group").toString();
        if (!g.isEmpty() && !g.startsWith('[')) {
            g = QStringLiteral("[%1]").arg(g);
        }
        return g;
    }
    if (body.contains("deck")) {
        const int n = body.value("deck").toInt(0);
        if (n >= 1) {
            return PlayerManager::groupForDeck(n - 1);
        }
    }
    if (body.contains("sampler")) {
        const int n = body.value("sampler").toInt(0);
        if (n >= 1) {
            return PlayerManager::groupForSampler(n - 1);
        }
    }
    if (body.contains("preview")) {
        const int n = body.value("preview").toInt(0);
        if (n >= 1) {
            return PlayerManager::groupForPreviewDeck(n - 1);
        }
    }
    return QString();
}

} // namespace

LocalApiServer::LocalApiServer(PlayerManager* pPlayerManager,
        Library* pLibrary,
        EffectsManager* pEffectsManager,
        RecordingManager* pRecordingManager,
        UserSettingsPointer pConfig,
        QObject* pParent)
        : QObject(pParent),
          m_pPlayerManager(pPlayerManager),
          m_pLibrary(pLibrary),
          m_pEffectsManager(pEffectsManager),
          m_pRecordingManager(pRecordingManager),
          m_pConfig(std::move(pConfig)),
          m_pServer(new QTcpServer(this)),
          m_port(static_cast<quint16>(kDefaultPort)),
          m_running(false) {
}

LocalApiServer::~LocalApiServer() {
    stop();
}

void LocalApiServer::start() {
    if (m_running) {
        return;
    }

    const bool enabled = m_pConfig
            ? m_pConfig->getValue<bool>(ConfigKey("[Api]", "enabled"), true)
            : true;
    const auto& args = CmdlineArgs::Instance();
    if (args.getApiDisabled()) {
        qInfo() << "Local API server disabled via --no-api";
        return;
    }
    if (!enabled) {
        qInfo() << "Local API server disabled via [Api],enabled";
        return;
    }

    int port = m_pConfig
            ? m_pConfig->getValue<int>(ConfigKey("[Api]", "port"), kDefaultPort)
            : kDefaultPort;
    if (args.getApiPortSet()) {
        port = args.getApiPort();
    }
    m_port = static_cast<quint16>(std::clamp(port, 1, 65535));

    if (!m_pServer->listen(QHostAddress::LocalHost, m_port)) {
        qWarning() << "Local API server failed to listen on 127.0.0.1:" << m_port
                   << m_pServer->errorString();
        return;
    }

    connect(m_pServer, &QTcpServer::newConnection, this, &LocalApiServer::slotNewConnection);
    m_running = true;
    qInfo().noquote() << QStringLiteral("Local API server listening on http://127.0.0.1:%1")
                                 .arg(m_port);
}

void LocalApiServer::stop() {
    if (!m_running) {
        return;
    }
    disconnect(m_pServer, &QTcpServer::newConnection, this, &LocalApiServer::slotNewConnection);
    m_pServer->close();
    for (auto it = m_buffers.begin(); it != m_buffers.end(); ++it) {
        QTcpSocket* pSocket = it.key();
        if (pSocket != nullptr) {
            pSocket->disconnect(this);
            pSocket->close();
            pSocket->deleteLater();
        }
    }
    m_buffers.clear();
    m_running = false;
}

bool LocalApiServer::tryExtractHttpRequest(
        QByteArray* pBuffer, HttpRequest* pRequest, bool* pTooLarge) {
    if (pBuffer == nullptr || pRequest == nullptr) {
        return false;
    }
    if (pTooLarge != nullptr) {
        *pTooLarge = false;
    }
    if (pBuffer->size() > kMaxRequestBytes) {
        if (pTooLarge != nullptr) {
            *pTooLarge = true;
        }
        return false;
    }

    const int headerEnd = pBuffer->indexOf("\r\n\r\n");
    if (headerEnd < 0) {
        return false;
    }

    const QByteArray headerBlock = pBuffer->left(headerEnd);
    const QList<QByteArray> lines = headerBlock.split('\n');
    if (lines.isEmpty()) {
        return false;
    }

    const QByteArray requestLine = lines.first().trimmed();
    const QList<QByteArray> tokens = requestLine.split(' ');
    if (tokens.size() < 2) {
        return false;
    }

    int contentLength = 0;
    bool keepAlive = true;
    for (int i = 1; i < lines.size(); ++i) {
        const QByteArray line = lines.at(i).trimmed();
        const int colon = line.indexOf(':');
        if (colon <= 0) {
            continue;
        }
        const QByteArray key = line.left(colon).trimmed().toLower();
        const QByteArray val = line.mid(colon + 1).trimmed().toLower();
        if (key == "content-length") {
            contentLength = val.toInt();
        } else if (key == "connection") {
            keepAlive = (val != "close");
        }
    }

    if (contentLength < 0 || contentLength > kMaxRequestBytes) {
        if (pTooLarge != nullptr) {
            *pTooLarge = true;
        }
        return false;
    }

    const int bodyStart = headerEnd + 4;
    if (pBuffer->size() < bodyStart + contentLength) {
        return false;
    }

    pRequest->method = QString::fromUtf8(tokens.at(0)).toUpper();
    const QString target = QString::fromUtf8(tokens.at(1));
    const int qIdx = target.indexOf('?');
    if (qIdx >= 0) {
        pRequest->path = target.left(qIdx);
        pRequest->query = target.mid(qIdx + 1);
    } else {
        pRequest->path = target;
        pRequest->query.clear();
    }
    pRequest->body = pBuffer->mid(bodyStart, contentLength);
    pRequest->keepAlive = keepAlive;
    pBuffer->remove(0, bodyStart + contentLength);
    return true;
}

void LocalApiServer::slotNewConnection() {
    while (m_pServer->hasPendingConnections()) {
        QTcpSocket* pSocket = m_pServer->nextPendingConnection();
        if (pSocket == nullptr) {
            continue;
        }
        m_buffers.insert(pSocket, QByteArray());
        connect(pSocket, &QTcpSocket::readyRead, this, &LocalApiServer::slotSocketReadyRead);
        connect(pSocket, &QTcpSocket::disconnected, this, &LocalApiServer::slotSocketDisconnected);
    }
}

void LocalApiServer::slotSocketDisconnected() {
    auto* pSocket = qobject_cast<QTcpSocket*>(sender());
    if (pSocket == nullptr) {
        return;
    }
    m_buffers.remove(pSocket);
    pSocket->deleteLater();
}

void LocalApiServer::slotSocketReadyRead() {
    auto* pSocket = qobject_cast<QTcpSocket*>(sender());
    if (pSocket == nullptr) {
        return;
    }
    QByteArray& buffer = m_buffers[pSocket];
    buffer.append(pSocket->readAll());

    HttpRequest req;
    bool tooLarge = false;
    while (tryExtractHttpRequest(&buffer, &req, &tooLarge)) {
        int statusCode = 200;
        const QJsonObject resp = handleRequest(req, &statusCode);
        sendJsonResponse(pSocket, statusCode, resp, req.keepAlive);
        if (!req.keepAlive) {
            buffer.clear();
            return;
        }
    }
    if (tooLarge) {
        QJsonObject err;
        err.insert("ok", false);
        err.insert("error", "Payload too large");
        sendJsonResponse(pSocket, 413, err, false);
        buffer.clear();
    }
}

void LocalApiServer::sendJsonResponse(
        QTcpSocket* pSocket, int statusCode, const QJsonObject& obj, bool keepAlive) {
    if (pSocket == nullptr) {
        return;
    }
    const QByteArray jsonBytes = QJsonDocument(obj).toJson(QJsonDocument::Compact);
    QByteArray header;
    header.append("HTTP/1.1 ");
    header.append(QByteArray::number(statusCode));
    header.append(' ');
    header.append(statusTextForCode(statusCode));
    header.append("\r\nContent-Type: application/json; charset=utf-8\r\nContent-Length: ");
    header.append(QByteArray::number(jsonBytes.size()));
    header.append(keepAlive ? "\r\nConnection: keep-alive\r\n\r\n" : "\r\nConnection: close\r\n\r\n");
    pSocket->write(header);
    pSocket->write(jsonBytes);
    pSocket->flush();
    if (!keepAlive) {
        pSocket->disconnectFromHost();
    }
}

QJsonObject LocalApiServer::trackToJson(const Track* pTrack) const {
    QJsonObject obj;
    if (pTrack == nullptr) {
        return obj;
    }
    obj.insert("id", pTrack->getId().toVariant().toInt());
    obj.insert("location", pTrack->getLocation());
    obj.insert("title", pTrack->getTitle());
    obj.insert("artist", pTrack->getArtist());
    obj.insert("album", pTrack->getAlbum());
    obj.insert("genre", pTrack->getGenre());
    obj.insert("bpm", pTrack->getBpm());
    obj.insert("key", pTrack->getKeyText());
    obj.insert("duration", pTrack->getDuration());
    return obj;
}

QJsonObject LocalApiServer::playerToJson(const QString& group) const {
    QJsonObject obj;
    obj.insert("group", group);

    if (m_pPlayerManager != nullptr) {
        BaseTrackPlayer* pPlayer = m_pPlayerManager->getPlayer(group);
        if (pPlayer != nullptr) {
            const TrackPointer pTrack = pPlayer->getLoadedTrack();
            if (pTrack) {
                obj.insert("track", trackToJson(pTrack.get()));
            } else {
                obj.insert("track", QJsonValue::Null);
            }
        }
    }

    static const char* kPlayerItems[] = {
            "play",
            "playposition",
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
            "slip_enabled",
            "repeat",
            "filterHigh",
            "filterMid",
            "filterLow",
            "intro_start_position",
            "intro_end_position",
            "outro_start_position",
            "outro_end_position",
            "track_samples",
            "track_samplerate",
            "beat_distance",
            "vu_meter",
            "vu_meter_left",
            "vu_meter_right",
            "peak_indicator",
    };
    for (const char* item : kPlayerItems) {
        insertControlIfExists(&obj, group, QString::fromLatin1(item));
    }

    QJsonArray hotcues;
    for (int i = 1; i <= 8; ++i) {
        double enabledVal = 0.0;
        const QString enabledItem = QStringLiteral("hotcue_%1_enabled").arg(i);
        if (readControlIfExists(group, enabledItem, &enabledVal) && enabledVal > 0.0) {
            QJsonObject hc;
            hc.insert("index", i);
            hc.insert("enabled", true);
            double posVal = 0.0;
            if (readControlIfExists(group, QStringLiteral("hotcue_%1_position").arg(i), &posVal)) {
                hc.insert("position", posVal);
            }
            hotcues.append(hc);
        }
    }
    obj.insert("hotcues", hotcues);

    if (m_pEffectsManager != nullptr) {
        const QuickEffectChainPointer pQuick = m_pEffectsManager->getQuickEffectChain(group);
        if (pQuick) {
            obj.insert("quick_effect", pQuick->presetName());
        }
    }

    return obj;
}

QJsonObject LocalApiServer::buildStateSnapshot() const {
    QJsonObject state;
    state.insert("ok", true);

    QJsonArray decks;
    QJsonArray samplers;
    QJsonArray previewDecks;
    if (m_pPlayerManager != nullptr) {
        const int numDecks = m_pPlayerManager->numberOfDecks();
        for (int i = 0; i < numDecks; ++i) {
            QJsonObject d = playerToJson(PlayerManager::groupForDeck(i));
            d.insert("deck", i + 1);
            decks.append(d);
        }
        const int numSamplers = m_pPlayerManager->numberOfSamplers();
        for (int i = 0; i < numSamplers; ++i) {
            QJsonObject s = playerToJson(PlayerManager::groupForSampler(i));
            s.insert("sampler", i + 1);
            samplers.append(s);
        }
        const int numPreviews = m_pPlayerManager->numberOfPreviewDecks();
        for (int i = 0; i < numPreviews; ++i) {
            QJsonObject p = playerToJson(PlayerManager::groupForPreviewDeck(i));
            p.insert("preview", i + 1);
            previewDecks.append(p);
        }
    }
    state.insert("decks", decks);
    state.insert("samplers", samplers);
    state.insert("preview_decks", previewDecks);

    QJsonObject master;
    insertControlIfExists(&master, QStringLiteral("[Master]"), QStringLiteral("crossfader"));
    insertControlIfExists(&master, QStringLiteral("[Master]"), QStringLiteral("gain"));
    insertControlIfExists(&master, QStringLiteral("[Master]"), QStringLiteral("headMix"));
    insertControlIfExists(&master, QStringLiteral("[Master]"), QStringLiteral("headGain"));
    insertControlIfExists(&master, QStringLiteral("[Mixer Profile]"), QStringLiteral("xFaderCurve"));
    insertControlIfExists(&master, QStringLiteral("[Master]"), QStringLiteral("vu_meter"));
    insertControlIfExists(&master, QStringLiteral("[Master]"), QStringLiteral("vu_meter_left"));
    insertControlIfExists(&master, QStringLiteral("[Master]"), QStringLiteral("vu_meter_right"));
    insertControlIfExists(&master, QStringLiteral("[Master]"), QStringLiteral("peak_indicator"));
    insertControlIfExists(&master, QStringLiteral("[App]"), QStringLiteral("num_decks"));
    insertControlIfExists(&master, QStringLiteral("[App]"), QStringLiteral("num_samplers"));
    state.insert("master", master);

    QJsonObject autodj;
    insertControlIfExists(&autodj, QStringLiteral("[AutoDJ]"), QStringLiteral("enabled"));
    state.insert("autodj", autodj);

    QJsonObject rec;
    if (m_pRecordingManager != nullptr) {
        rec.insert("active", m_pRecordingManager->isRecordingActive());
        rec.insert("file", m_pRecordingManager->getRecordingFile());
        rec.insert("location", m_pRecordingManager->getRecordingLocation());
    }
    insertControlIfExists(&rec, QStringLiteral("[Recording]"), QStringLiteral("status"));
    state.insert("recording", rec);

    QJsonArray effects;
    if (m_pEffectsManager != nullptr) {
        for (int unit = 1; unit <= 4; ++unit) {
            const QString group = QStringLiteral("[EffectRack1_EffectUnit%1]").arg(unit);
            const EffectChainPointer pChain = m_pEffectsManager->getEffectChain(group);
            if (!pChain) {
                continue;
            }
            QJsonObject u;
            u.insert("unit", unit);
            u.insert("group", group);
            u.insert("preset", pChain->presetName());
            u.insert("empty", pChain->isEmpty());
            insertControlIfExists(&u, group, QStringLiteral("enabled"));
            insertControlIfExists(&u, group, QStringLiteral("mix"));
            insertControlIfExists(&u, group, QStringLiteral("super1"));
            effects.append(u);
        }
    }
    state.insert("effects", effects);

    return state;
}

QJsonObject LocalApiServer::handleRequest(const HttpRequest& req, int* pStatusCode) {
    *pStatusCode = 200;

    if (req.method == QStringLiteral("GET") && req.path == QStringLiteral("/health")) {
        QJsonObject obj;
        obj.insert("ok", true);
        obj.insert("version", QStringLiteral("2.5.6-custom-osc"));
        obj.insert("port", static_cast<int>(m_port));
        obj.insert("decks", m_pPlayerManager ? m_pPlayerManager->numberOfDecks() : 0);
        obj.insert("samplers", m_pPlayerManager ? m_pPlayerManager->numberOfSamplers() : 0);
        obj.insert("preview_decks", m_pPlayerManager ? m_pPlayerManager->numberOfPreviewDecks() : 0);
        return obj;
    }

    if (req.method == QStringLiteral("GET") && req.path == QStringLiteral("/state")) {
        return buildStateSnapshot();
    }

    if (req.method == QStringLiteral("GET") && req.path == QStringLiteral("/control")) {
        const QUrlQuery query(req.query);
        QString group = query.queryItemValue(QStringLiteral("group"));
        const QString item = query.queryItemValue(QStringLiteral("item"));
        if (!group.isEmpty() && !group.startsWith('[')) {
            group = QStringLiteral("[%1]").arg(group);
        }
        const ConfigKey key(group, item);
        const bool exists = ControlObject::exists(key);
        QJsonObject obj;
        obj.insert("ok", exists);
        obj.insert("exists", exists);
        obj.insert("group", group);
        obj.insert("item", item);
        if (exists) {
            obj.insert("value", ControlObject::get(key));
        } else {
            *pStatusCode = 404;
            obj.insert("error", QStringLiteral("ControlObject not found"));
        }
        return obj;
    }

    QJsonObject body;
    if (!req.body.isEmpty()) {
        const QJsonDocument doc = QJsonDocument::fromJson(req.body);
        if (doc.isNull() || !doc.isObject()) {
            *pStatusCode = 400;
            QJsonObject err;
            err.insert("ok", false);
            err.insert("error", QStringLiteral("Invalid JSON body"));
            return err;
        }
        body = doc.object();
    }

    if (req.method == QStringLiteral("POST") && req.path == QStringLiteral("/control")) {
        QString group = body.value("group").toString();
        if (!group.isEmpty() && !group.startsWith('[')) {
            group = QStringLiteral("[%1]").arg(group);
        }
        const QString item = body.value("item").toString();
        const ConfigKey key(group, item);
        if (!ControlObject::exists(key)) {
            *pStatusCode = 404;
            QJsonObject err;
            err.insert("ok", false);
            err.insert("group", group);
            err.insert("item", item);
            err.insert("error", QStringLiteral("ControlObject not found"));
            return err;
        }
        const bool toggle = body.value("toggle").toBool(false);
        const double newVal = toggle
                ? (ControlObject::get(key) > 0.0 ? 0.0 : 1.0)
                : body.value("value").toDouble(0.0);
        ControlObject::set(key, newVal);
        QJsonObject obj;
        obj.insert("ok", true);
        obj.insert("group", group);
        obj.insert("item", item);
        obj.insert("value", ControlObject::get(key));
        return obj;
    }

    if (req.method == QStringLiteral("POST") && req.path == QStringLiteral("/controls/batch")) {
        const QJsonArray controls = body.value("controls").toArray();
        const bool readOnly = body.value("op").toString() == QStringLiteral("get");
        QJsonArray results;
        for (const QJsonValue& val : controls) {
            const QJsonObject itemObj = val.toObject();
            QString group = itemObj.value("group").toString();
            if (!group.isEmpty() && !group.startsWith('[')) {
                group = QStringLiteral("[%1]").arg(group);
            }
            const QString item = itemObj.value("item").toString();
            const ConfigKey key(group, item);
            QJsonObject r;
            r.insert("group", group);
            r.insert("item", item);
            if (!ControlObject::exists(key)) {
                r.insert("ok", false);
                r.insert("error", QStringLiteral("not found"));
            } else {
                if (!readOnly) {
                    const bool toggle = itemObj.value("toggle").toBool(false);
                    const double v = toggle
                            ? (ControlObject::get(key) > 0.0 ? 0.0 : 1.0)
                            : itemObj.value("value").toDouble(0.0);
                    ControlObject::set(key, v);
                }
                r.insert("ok", true);
                r.insert("value", ControlObject::get(key));
            }
            results.append(r);
        }
        QJsonObject obj;
        obj.insert("ok", true);
        obj.insert("results", results);
        return obj;
    }

    if (req.method == QStringLiteral("POST") && req.path == QStringLiteral("/player/load")) {
        if (m_pPlayerManager == nullptr) {
            *pStatusCode = 500;
            return QJsonObject{{"ok", false}, {"error", QStringLiteral("PlayerManager unavailable")}};
        }
        const QString group = resolveTargetGroup(body);
        const QString location = body.value("location").toString();
        const bool play = body.value("play").toBool(false);
        if (group.isEmpty() || location.isEmpty()) {
            *pStatusCode = 400;
            return QJsonObject{{"ok", false}, {"error", QStringLiteral("target group/deck/sampler and location required")}};
        }
        m_pPlayerManager->slotLoadLocationToPlayer(location, group, play);
        QJsonObject obj;
        obj.insert("ok", true);
        obj.insert("group", group);
        obj.insert("location", location);
        obj.insert("play", play);
        return obj;
    }

    if (req.method == QStringLiteral("POST") && req.path == QStringLiteral("/player/clone")) {
        if (m_pPlayerManager == nullptr) {
            *pStatusCode = 500;
            return QJsonObject{{"ok", false}, {"error", QStringLiteral("PlayerManager unavailable")}};
        }
        const QString source = body.value("source").toString();
        const QString target = body.value("target").toString();
        if (source.isEmpty() || target.isEmpty()) {
            *pStatusCode = 400;
            return QJsonObject{{"ok", false}, {"error", QStringLiteral("source and target required")}};
        }
        m_pPlayerManager->slotCloneDeck(source, target);
        return QJsonObject{{"ok", true}, {"source", source}, {"target", target}};
    }

    if (req.method == QStringLiteral("POST") && req.path == QStringLiteral("/samplers/count")) {
        if (m_pPlayerManager == nullptr) {
            *pStatusCode = 500;
            return QJsonObject{{"ok", false}, {"error", QStringLiteral("PlayerManager unavailable")}};
        }
        const int count = std::clamp(body.value("count").toInt(8), 1, 64);
        m_pPlayerManager->slotChangeNumSamplers(static_cast<double>(count));
        QJsonObject obj;
        obj.insert("ok", true);
        obj.insert("num_samplers", m_pPlayerManager->numberOfSamplers());
        return obj;
    }

    if (req.method == QStringLiteral("POST") && req.path == QStringLiteral("/library/search")) {
        if (m_pLibrary == nullptr) {
            *pStatusCode = 500;
            return QJsonObject{{"ok", false}, {"error", QStringLiteral("Library unavailable")}};
        }
        const QString q = body.value("query").toString();
        m_pLibrary->searchTracksInCollection(q);
        return QJsonObject{{"ok", true}, {"query", q}};
    }

    if (req.method == QStringLiteral("POST") && req.path == QStringLiteral("/library/select")) {
        if (m_pLibrary == nullptr) {
            *pStatusCode = 500;
            return QJsonObject{{"ok", false}, {"error", QStringLiteral("Library unavailable")}};
        }
        const int trackIdInt = body.value("track_id").toInt(0);
        const QVariant trackIdVar(trackIdInt);
        const TrackId tid(trackIdVar);
        if (!tid.isValid()) {
            *pStatusCode = 400;
            return QJsonObject{{"ok", false}, {"error", QStringLiteral("Valid track_id required")}};
        }
        emit m_pLibrary->selectTrack(tid);
        return QJsonObject{{"ok", true}, {"track_id", trackIdInt}};
    }

    if (req.method == QStringLiteral("POST") && req.path == QStringLiteral("/library/view")) {
        if (m_pLibrary == nullptr) {
            *pStatusCode = 500;
            return QJsonObject{{"ok", false}, {"error", QStringLiteral("Library unavailable")}};
        }
        const QString view = body.value("view").toString();
        if (view.isEmpty()) {
            *pStatusCode = 400;
            return QJsonObject{{"ok", false}, {"error", QStringLiteral("view required")}};
        }
        m_pLibrary->slotSwitchToView(view);
        return QJsonObject{{"ok", true}, {"view", view}};
    }

    if (req.method == QStringLiteral("POST") && req.path == QStringLiteral("/library/add_dir")) {
        if (m_pLibrary == nullptr) {
            *pStatusCode = 500;
            return QJsonObject{{"ok", false}, {"error", QStringLiteral("Library unavailable")}};
        }
        const QString dir = body.value("directory").toString();
        if (dir.isEmpty()) {
            *pStatusCode = 400;
            return QJsonObject{{"ok", false}, {"error", QStringLiteral("directory required")}};
        }
        const bool added = m_pLibrary->requestAddDir(dir);
        return QJsonObject{{"ok", added}, {"directory", dir}};
    }

    if (req.method == QStringLiteral("POST") && req.path == QStringLiteral("/library/rescan")) {
        TrackCollectionManager* pTcm = m_pLibrary ? m_pLibrary->trackCollectionManager() : nullptr;
        if (pTcm == nullptr) {
            *pStatusCode = 500;
            return QJsonObject{{"ok", false}, {"error", QStringLiteral("TrackCollectionManager unavailable")}};
        }
        pTcm->startLibraryScan();
        return QJsonObject{{"ok", true}, {"scanning", true}};
    }

    if (req.method == QStringLiteral("POST") && req.path == QStringLiteral("/autodj/enqueue")) {
        TrackCollectionManager* pTcm = m_pLibrary ? m_pLibrary->trackCollectionManager() : nullptr;
        TrackCollection* pTc = pTcm ? pTcm->internalCollection() : nullptr;
        if (pTcm == nullptr || pTc == nullptr) {
            *pStatusCode = 500;
            return QJsonObject{{"ok", false}, {"error", QStringLiteral("TrackCollection unavailable")}};
        }
        QList<TrackId> ids;
        const QJsonArray idArr = body.value("track_ids").toArray();
        for (const QJsonValue& v : idArr) {
            const QVariant idVar(v.toInt(0));
            const TrackId tid(idVar);
            if (tid.isValid()) {
                ids.append(tid);
            }
        }
        const QJsonArray locArr = body.value("locations").toArray();
        if (!locArr.isEmpty()) {
            QList<QString> locations;
            for (const QJsonValue& v : locArr) {
                const QString loc = v.toString();
                if (!loc.isEmpty()) {
                    locations.append(loc);
                }
            }
            if (!locations.isEmpty()) {
                ids.append(pTcm->resolveTrackIdsFromLocations(locations));
            }
        }
        if (ids.isEmpty()) {
            *pStatusCode = 400;
            return QJsonObject{{"ok", false}, {"error", QStringLiteral("No valid track_ids or locations resolved")}};
        }
        const QString pos = body.value("position").toString(QStringLiteral("bottom")).toLower();
        PlaylistDAO::AutoDJSendLoc sendLoc = PlaylistDAO::AutoDJSendLoc::BOTTOM;
        if (pos == QStringLiteral("top")) {
            sendLoc = PlaylistDAO::AutoDJSendLoc::TOP;
        } else if (pos == QStringLiteral("replace")) {
            sendLoc = PlaylistDAO::AutoDJSendLoc::REPLACE;
        }
        pTc->getPlaylistDAO().addTracksToAutoDJQueue(ids, sendLoc);
        return QJsonObject{
                {"ok", true},
                {"enqueued", static_cast<int>(ids.size())},
                {"position", pos},
        };
    }

    if (req.method == QStringLiteral("POST") && req.path == QStringLiteral("/autodj/clear")) {
        TrackCollectionManager* pTcm = m_pLibrary ? m_pLibrary->trackCollectionManager() : nullptr;
        TrackCollection* pTc = pTcm ? pTcm->internalCollection() : nullptr;
        if (pTc == nullptr) {
            *pStatusCode = 500;
            return QJsonObject{{"ok", false}, {"error", QStringLiteral("TrackCollection unavailable")}};
        }
        pTc->getPlaylistDAO().clearAutoDJQueue();
        return QJsonObject{{"ok", true}, {"cleared", true}};
    }

    if (req.method == QStringLiteral("GET") && req.path == QStringLiteral("/effects")) {
        if (m_pEffectsManager == nullptr) {
            *pStatusCode = 500;
            return QJsonObject{{"ok", false}, {"error", QStringLiteral("EffectsManager unavailable")}};
        }
        const auto pPresetMgr = m_pEffectsManager->getChainPresetManager();
        QJsonArray chainPresets;
        QJsonArray quickPresets;
        if (pPresetMgr) {
            for (const auto& pPreset : pPresetMgr->getPresetsSorted()) {
                if (pPreset) {
                    chainPresets.append(pPreset->name());
                }
            }
            for (const auto& pPreset : pPresetMgr->getQuickEffectPresetsSorted()) {
                if (pPreset) {
                    quickPresets.append(pPreset->name());
                }
            }
        }
        return QJsonObject{
                {"ok", true},
                {"chain_presets", chainPresets},
                {"quick_effect_presets", quickPresets},
        };
    }

    if (req.method == QStringLiteral("POST") && req.path == QStringLiteral("/effects/load")) {
        if (m_pEffectsManager == nullptr) {
            *pStatusCode = 500;
            return QJsonObject{{"ok", false}, {"error", QStringLiteral("EffectsManager unavailable")}};
        }
        const auto pPresetMgr = m_pEffectsManager->getChainPresetManager();
        if (!pPresetMgr) {
            *pStatusCode = 500;
            return QJsonObject{{"ok", false}, {"error", QStringLiteral("EffectChainPresetManager unavailable")}};
        }

        if (body.contains("quick_effect")) {
            QString group = body.value("group").toString();
            if (group.isEmpty() && body.contains("deck")) {
                const int deck = body.value("deck").toInt(1);
                if (deck >= 1) {
                    group = PlayerManager::groupForDeck(deck - 1);
                }
            }
            if (!group.isEmpty() && !group.startsWith('[')) {
                group = QStringLiteral("[%1]").arg(group);
            }
            const QuickEffectChainPointer pQuick = m_pEffectsManager->getQuickEffectChain(group);
            if (!pQuick) {
                *pStatusCode = 404;
                return QJsonObject{{"ok", false}, {"error", QStringLiteral("QuickEffectChain not found")}};
            }
            const QString presetName = body.value("quick_effect").toString();
            EffectChainPresetPointer pFound;
            for (const auto& pPreset : pPresetMgr->getQuickEffectPresetsSorted()) {
                if (pPreset && pPreset->name().compare(presetName, Qt::CaseInsensitive) == 0) {
                    pFound = pPreset;
                    break;
                }
            }
            if (!pFound) {
                *pStatusCode = 404;
                return QJsonObject{{"ok", false}, {"error", QStringLiteral("QuickEffect preset not found")}, {"quick_effect", presetName}};
            }
            pQuick->loadChainPreset(pFound);
            return QJsonObject{{"ok", true}, {"group", group}, {"quick_effect", pFound->name()}};
        }

        const int unit = body.value("unit").toInt(1);
        const QString unitGroup = QStringLiteral("[EffectRack1_EffectUnit%1]").arg(unit);
        const EffectChainPointer pChain = m_pEffectsManager->getEffectChain(unitGroup);
        if (!pChain) {
            *pStatusCode = 404;
            return QJsonObject{{"ok", false}, {"error", QStringLiteral("EffectUnit not found")}};
        }
        if (body.value("clear").toBool(false)) {
            pChain->loadEmptyNamelessPreset();
            return QJsonObject{{"ok", true}, {"unit", unit}, {"cleared", true}};
        }
        const QString presetName = body.value("preset").toString();
        EffectChainPresetPointer pFound = pPresetMgr->getPreset(presetName);
        if (!pFound) {
            for (const auto& pPreset : pPresetMgr->getPresetsSorted()) {
                if (pPreset && pPreset->name().compare(presetName, Qt::CaseInsensitive) == 0) {
                    pFound = pPreset;
                    break;
                }
            }
        }
        if (!pFound) {
            *pStatusCode = 404;
            return QJsonObject{{"ok", false}, {"error", QStringLiteral("Effect chain preset not found")}, {"preset", presetName}};
        }
        pChain->loadChainPreset(pFound);
        return QJsonObject{{"ok", true}, {"unit", unit}, {"preset", pFound->name()}};
    }

    if (req.method == QStringLiteral("POST") && req.path == QStringLiteral("/recording")) {
        if (m_pRecordingManager == nullptr) {
            *pStatusCode = 500;
            return QJsonObject{{"ok", false}, {"error", QStringLiteral("RecordingManager unavailable")}};
        }
        const QString action = body.value("action").toString(QStringLiteral("status")).toLower();
        if (action == QStringLiteral("start")) {
            m_pRecordingManager->startRecording();
        } else if (action == QStringLiteral("stop")) {
            m_pRecordingManager->stopRecording();
        } else if (action == QStringLiteral("toggle")) {
            m_pRecordingManager->slotToggleRecording(1.0);
        }
        return QJsonObject{
                {"ok", true},
                {"action", action},
                {"active", m_pRecordingManager->isRecordingActive()},
                {"file", m_pRecordingManager->getRecordingFile()},
                {"location", m_pRecordingManager->getRecordingLocation()},
        };
    }

    *pStatusCode = 404;
    return QJsonObject{{"ok", false}, {"error", QStringLiteral("Unknown route")}, {"path", req.path}};
}

} // namespace mixxx
