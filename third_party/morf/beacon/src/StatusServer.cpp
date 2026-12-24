/*
 * morfBeacon
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "morfbeacon/StatusServer.h"
#include "morfbeacon/IMetricsProvider.h"
#include "morfbeacon/PortAllocator.h"

#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>
#include <QHostAddress>
#include <QHostInfo>
#include <QJsonObject>
#include <QJsonArray>
#include <QJsonDocument>
#include <QDateTime>

#include <utility>

namespace morfbeacon {

namespace {
constexpr int kMaxRequestBytes = 8192; // garde-fou : une requete GET est minuscule
constexpr int kHeaderTimeoutMs = 5000; // delai max pour recevoir les en-tetes complets
}

StatusServer::StatusServer(PresenceConfig config, IMetricsProvider* provider, QObject* parent)
    : QObject(parent),
      m_config(std::move(config)),
      m_provider(provider),
      m_server(new QTcpServer(this)) {
    connect(m_server, &QTcpServer::newConnection, this, &StatusServer::onNewConnection);
}

StatusServer::~StatusServer() = default;

bool StatusServer::start() {
    if (m_config.statusPort == 0)
        return false;

    m_uptime.start();

    QHostAddress addr(m_config.statusBindAddress);
    if (addr.isNull())
        addr = QHostAddress(QHostAddress::AnyIPv4);

    // Port occupe : un autre est pris et annonce (voir PortAllocator.h).
    return listenPreferred(*m_server, addr, m_config.statusPort);
}

void StatusServer::stop() {
    m_server->close();
}

bool StatusServer::isListening() const {
    return m_server->isListening();
}

quint16 StatusServer::port() const {
    return m_server->isListening() ? m_server->serverPort() : 0;
}

void StatusServer::onNewConnection() {
    while (m_server->hasPendingConnections()) {
        QTcpSocket* sock = m_server->nextPendingConnection();

        connect(sock, &QTcpSocket::readyRead, this, [this, sock]() {
            QByteArray buf = sock->property("buf").toByteArray();
            buf += sock->readAll();

            const int headerEnd = buf.indexOf("\r\n\r\n");
            if (headerEnd < 0) {
                if (buf.size() > kMaxRequestBytes) {
                    sock->abort();
                    return;
                }
                sock->setProperty("buf", buf); // en-tetes incomplets : on attend la suite
                return;
            }

            const int lineEnd = buf.indexOf("\r\n");
            const QByteArray requestLine = buf.left(lineEnd);
            handleRequest(sock, requestLine);
        });

        connect(sock, &QTcpSocket::disconnected, sock, &QObject::deleteLater);

        // Delai sur les connexions incomplètes : sans lui, un client qui ouvre la socket
        // puis n'envoie jamais ses en-têtes l'occuperait indéfiniment (un lot de ces
        // clients épuiserait les descripteurs du service). 5 s suffisent largement pour
        // une requête GET minuscule ; `sock` sert d'objet-contexte, donc socket déjà
        // détruite = timer annulé. La propriété "handled" distingue une requête déjà
        // servie (fermeture gérée par handleRequest) d'une requête restée muette.
        QTimer::singleShot(kHeaderTimeoutMs, sock, [sock]() {
            if (!sock->property("handled").toBool())
                sock->abort();
        });
    }
}

void StatusServer::handleRequest(QTcpSocket* sock, const QByteArray& requestLine) {
    sock->setProperty("handled", true); // requête reçue : le délai d'en-têtes ne s'applique plus
    const QList<QByteArray> parts = requestLine.split(' ');
    const QByteArray method = parts.value(0);
    const QByteArray path   = parts.value(1);

    int        code   = 200;
    QByteArray reason  = "OK";
    QByteArray body;

    if (method != "GET") {
        code = 405; reason = "Method Not Allowed";
        body = "{\"error\":\"method not allowed\"}";
    } else if (path == "/status" || path.startsWith("/status?")) {
        body = buildStatusJson();
    } else if (path == "/healthz") {
        body = "{\"status\":\"ok\"}";
    } else {
        code = 404; reason = "Not Found";
        body = "{\"error\":\"not found\"}";
    }

    QByteArray resp;
    resp += "HTTP/1.1 " + QByteArray::number(code) + " " + reason + "\r\n";
    resp += "Content-Type: application/json; charset=utf-8\r\n";
    resp += "Content-Length: " + QByteArray::number(body.size()) + "\r\n";
    resp += "Access-Control-Allow-Origin: *\r\n"; // autorise un futur dashboard web
    resp += "Connection: close\r\n";
    resp += "\r\n";
    resp += body;

    sock->write(resp);
    sock->flush();
    // Fermeture ASYNCHRONE, jamais bloquante : Qt draine le tampon restant en
    // arriere-plan (ClosingState) puis ferme (disconnected -> deleteLater). L'ancienne
    // boucle waitForBytesWritten(2000) bloquait le thread principal le temps qu'un
    // client lent absorbe un /status riche ; sur un lien degrade, ce blocage affamait
    // le QTimer du heartbeat (MEME event-loop que ce serveur), si bien que le service
    // cessait d'emettre sa presence alors qu'il tournait -- source de fausses alertes
    // de panne dans tout le parc (ce serveur est le /status partage de morfBeacon).
    sock->disconnectFromHost();
    // Garde-fou anti-accumulation : un client mort laisserait la socket en ClosingState.
    // Coupure apres 10 s (large pour un client vivant). `sock` en objet-contexte :
    // socket deja detruite => timer annule.
    QTimer::singleShot(10000, sock, [sock]() {
        if (sock->state() != QAbstractSocket::UnconnectedState)
            sock->abort();
    });
}

QByteArray StatusServer::buildStatusJson() const {
    QJsonObject o;
    o["app"]      = m_config.appName;
    o["host"]     = QHostInfo::localHostName();
    o["role"]     = m_config.role.isEmpty()
                        ? QString::fromLatin1(PresenceConfig::kRoleHost)
                        : m_config.role;
    o["version"]  = m_config.version;
    o["state"]    = m_provider ? m_provider->state() : QStringLiteral("ok");
    o["uptime_s"] = static_cast<double>(m_uptime.isValid() ? m_uptime.elapsed() / 1000 : 0);
    o["ts"]       = static_cast<double>(QDateTime::currentSecsSinceEpoch());
    o["metrics"]  = m_provider ? m_provider->metrics() : QJsonObject{};

    // Etat du matériel (additif) : présent seulement si le service en déclare un.
    // Un service sans matériel renvoie {} et la clé n'apparait pas.
    if (m_provider) {
        const QJsonObject hw = m_provider->hardware();
        if (!hw.isEmpty())
            o["hardware"] = hw;
        // Activite en cours (additif, contrat `activity/1`) : absente si rien n'est
        // en cours ou si le service n'en declare pas.
        const QJsonObject act = m_provider->activity();
        if (!act.isEmpty())
            o["activity"] = act;
    }

    // Detail annonce (interface web + liste d'API) : publie ICI et pas dans le
    // heartbeat. Le datagramme annonce la CAPACITE (« web_ui »), ce document en
    // donne les moyens d'ouverture. Construit par describeService() -- le meme
    // point unique qu'un service servant son propre /status appelle -- pour que
    // les deux producteurs de /status ne puissent pas diverger.
    const QJsonObject detail = describeService(m_config, port());
    for (auto it = detail.constBegin(); it != detail.constEnd(); ++it)
        o[it.key()] = it.value();

    return QJsonDocument(o).toJson(QJsonDocument::Compact);
}

} // namespace morfbeacon
