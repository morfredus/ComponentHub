/*
 * morfUpdate - verified update executor
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#pragma once

#include "morfupdate/AgentConfig.h"

#include <QObject>

namespace morfupdate {

class OperationStore;

// URL de sante a interroger reellement. Un service dont le port etait pris en a recu
// un autre (attribution automatique de morfBeacon) : si ce n'est pas lui qui repond
// au port configure, le port annonce par son heartbeat local le remplace. Vide quand
// un AUTRE programme occupe le port configure et que le service n'a rien annonce.
QString serviceHealthUrl(const AgentTarget& target, int waitMs = 20000,
                         quint16 beaconPort = 45454);

// Executes an already accepted operation.  The public API can never provide a
// URL, command or filesystem path: this class derives every one of them from
// the installed configuration and the release manifest.
class UpdateEngine final : public QObject {
    Q_OBJECT
public:
    UpdateEngine(AgentConfig config, OperationStore* operations, QString stateDirectory,
                 QObject* parent = nullptr);

public slots:
    void run(const QString& operationId);

    // Relance manuelle d'un service déjà installé : ni téléchargement, ni
    // vérification, ni installation. Réutilise le journal d'opérations et le
    // helper privilégié (verbe --restart), puis vérifie /healthz. Séparé de run()
    // pour qu'un restart ne parte jamais dans le chemin d'installation.
    void restart(const QString& operationId);

private:
    bool fail(const QString& operationId, const QString& detail);

    // Auto-mise a jour : succession en deux temps (Linux seulement). Prepare le
    // nouveau paquet ET le paquet de rollback, persiste l'operation en Delegated,
    // puis delegue l'application a un applieur systemd detache. Ce processus est
    // ensuite arrete par l'applieur ; le successeur reconcilie au demarrage. Voir
    // Evolution/morfUpdate - auto-mise a jour (succession de processus).md.
    void runSelfUpdate(const QString& operationId);

    AgentConfig m_config;
    OperationStore* m_operations;
    QString m_stateDirectory;
};

} // namespace morfupdate
