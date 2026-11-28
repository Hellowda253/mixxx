#pragma once

#include <QByteArray>
#include <QHash>
#include <QJsonObject>
#include <QObject>
#include <QString>

#include "preferences/usersettings.h"

class EffectsManager;
class Library;
class PlayerManager;
class RecordingManager;
class Track;
class QTcpServer;
class QTcpSocket;

namespace mixxx {

/// Loopback-only HTTP/JSON API server (default 127.0.0.1:11121) giving MCP clients
/// deterministic live state snapshots, ControlObject access, player/library actions,
/// real effect preset loading, and recording control.
class LocalApiServer : public QObject {
    Q_OBJECT

  public:
    static constexpr int kDefaultPort = 11121;
    static constexpr int kMaxRequestBytes = 1024 * 1024;

    struct HttpRequest {
        QString method;
        QString path;
        QString query;
        QByteArray body;
        bool keepAlive = true;
    };

    LocalApiServer(PlayerManager* pPlayerManager,
            Library* pLibrary,
            EffectsManager* pEffectsManager,
            RecordingManager* pRecordingManager,
            UserSettingsPointer pConfig,
            QObject* pParent = nullptr);
    ~LocalApiServer() override;

    void start();
    void stop();

    bool isRunning() const {
        return m_running;
    }

    quint16 port() const {
        return m_port;
    }

    static bool tryExtractHttpRequest(
            QByteArray* pBuffer, HttpRequest* pRequest, bool* pTooLarge = nullptr);

  private slots:
    void slotNewConnection();
    void slotSocketReadyRead();
    void slotSocketDisconnected();

  private:
    QJsonObject handleRequest(const HttpRequest& req, int* pStatusCode);
    QJsonObject buildStateSnapshot() const;
    QJsonObject trackToJson(const Track* pTrack) const;
    QJsonObject playerToJson(const QString& group) const;

    void sendJsonResponse(
            QTcpSocket* pSocket, int statusCode, const QJsonObject& obj, bool keepAlive = true);

    PlayerManager* m_pPlayerManager;
    Library* m_pLibrary;
    EffectsManager* m_pEffectsManager;
    RecordingManager* m_pRecordingManager;
    UserSettingsPointer m_pConfig;
    QTcpServer* m_pServer;
    QHash<QTcpSocket*, QByteArray> m_buffers;
    quint16 m_port;
    bool m_running;
};

} // namespace mixxx
