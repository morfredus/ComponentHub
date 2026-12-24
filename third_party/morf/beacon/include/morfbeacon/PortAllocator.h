/*
 * morfBeacon
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#pragma once
#include <QFile>
#include <QHostAddress>
#include <QTcpServer>

namespace morfbeacon {

// -----------------------------------------------------------------------------
// Attribution automatique des ports.
//
// Il n'y a AUCUN arbitre central : c'est le noyau qui tranche. Ouvrir un port est
// atomique, deux programmes lances en meme temps ne peuvent donc pas obtenir le
// meme (le premier arrive est servi, le suivant passe au port suivant). Le port
// REELLEMENT obtenu part ensuite dans le heartbeat (status_port) : les
// consommateurs le decouvrent au lieu de le connaitre d'avance.
//
// Ordre d'essai : le port obtenu la fois precedente (memoire facultative, pour
// garder des adresses stables), puis le port prefere, puis la plage de repli.
// -----------------------------------------------------------------------------
constexpr quint16 kBasePort      = 8787;   // reserve a morfBeacon, jamais attribue
constexpr quint16 kFirstAutoPort = 8788;
constexpr quint16 kLastAutoPort  = 9199;

// preferred == 0 : aucun port souhaite, prendre le premier libre de la plage.
// memoryFile vide : pas de memoire. La memoire retient aussi le port prefere :
// si l'administrateur le change, l'ancien port memorise est abandonne.
inline bool listenPreferred(QTcpServer& server, const QHostAddress& address,
                            quint16 preferred, const QString& memoryFile = QString())
{
    if (!memoryFile.isEmpty()) {
        QFile f(memoryFile);
        if (f.open(QIODevice::ReadOnly)) {
            const QList<QByteArray> parts = f.readAll().trimmed().split(' ');
            const quint16 last = parts.value(1).toUShort();
            if (parts.value(0).toUShort() == preferred && last != 0 && last != preferred
                && server.listen(address, last))
                return true;
        }
    }

    bool ok = preferred != 0 && server.listen(address, preferred);
    for (int p = kFirstAutoPort; !ok && p <= kLastAutoPort; ++p)
        ok = server.listen(address, static_cast<quint16>(p));

    if (ok && !memoryFile.isEmpty()) {
        QFile f(memoryFile);
        if (f.open(QIODevice::WriteOnly))
            f.write(QByteArray::number(preferred) + ' ' + QByteArray::number(server.serverPort()));
    }
    return ok;
}

} // namespace morfbeacon
