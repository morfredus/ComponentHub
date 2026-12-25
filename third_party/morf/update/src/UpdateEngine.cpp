#include "morfupdate/UpdateEngine.h"

#include "morfupdate/OperationStore.h"
#include "morfupdate/ReleaseValidator.h"
#include "morfupdate/Version.h"

#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QHostInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkDatagram>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QProcess>
#include <QSaveFile>
#include <QTimer>
#include <QUdpSocket>
#include <QUrl>

#include <optional>

namespace morfupdate {
QString serviceHealthUrl(const AgentTarget& target, int waitMs, quint16 beaconPort) {
    if (target.healthUrl.isEmpty())
        return {};
    // L'ecoute s'ouvre AVANT de sonder : un service qui redemarre s'annonce aussitot.
    QUdpSocket beacon;
    beacon.bind(QHostAddress::AnyIPv4, beaconPort,
                QUdpSocket::ShareAddress | QUdpSocket::ReuseAddressHint);

    QUrl status(target.healthUrl);
    status.setPath(QStringLiteral("/status"));
    QNetworkAccessManager manager;
    QNetworkRequest request(status);
    request.setTransferTimeout(3000);
    QNetworkReply* reply = manager.get(request);
    QEventLoop loop;
    QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    loop.exec();
    const bool answered = reply->error() == QNetworkReply::NoError;
    const QString app =
        QJsonDocument::fromJson(reply->readAll()).object().value("app").toString();
    reply->deleteLater();
    const bool other = answered && !app.isEmpty()
        && app.compare(target.project, Qt::CaseInsensitive) != 0;
    if (answered && !other)
        return target.healthUrl;

    quint16 port = 0;
    QTimer::singleShot(waitMs, &loop, &QEventLoop::quit);
    const auto read = [&]() {
        while (beacon.hasPendingDatagrams()) {
            const QJsonObject o =
                QJsonDocument::fromJson(beacon.receiveDatagram().data()).object();
            // Le meme service tourne peut-etre sur d'autres machines : seule celle-ci compte.
            if (o.value("app").toString().compare(target.project, Qt::CaseInsensitive) == 0
                && o.value("host").toString().compare(QHostInfo::localHostName(),
                                                      Qt::CaseInsensitive) == 0
                && o.value("status_port").toInt() > 0) {
                port = static_cast<quint16>(o.value("status_port").toInt());
                loop.quit();
            }
        }
    };
    QObject::connect(&beacon, &QUdpSocket::readyRead, &loop, read);
    read();
    if (port == 0)
        loop.exec();

    if (port == 0)
        return other ? QString() : target.healthUrl;
    QUrl url(target.healthUrl);
    url.setPort(port);
    return url.toString();
}

namespace {

QString platformName() {
#ifdef Q_OS_WIN
    return QStringLiteral("windows-x86_64");
#elif defined(Q_PROCESSOR_ARM_64)
    return QStringLiteral("linux-arm64");
#else
    return QStringLiteral("linux-amd64");
#endif
}

QByteArray get(const QUrl& url, const QByteArray& token, QString* error, bool download = false) {
    QNetworkAccessManager manager;
    QNetworkRequest request(url);
    request.setRawHeader("Accept", download ? "application/octet-stream" : "application/vnd.github+json");
    request.setRawHeader("User-Agent", "morfUpdate-agent");
    if (!token.isEmpty()) request.setRawHeader("Authorization", "Bearer " + token);
    QNetworkReply* reply = manager.get(request);
    QEventLoop loop;
    QTimer timeout;
    timeout.setSingleShot(true);
    QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    QObject::connect(&timeout, &QTimer::timeout, reply, &QNetworkReply::abort);
    timeout.start(30000);
    loop.exec();
    const QByteArray body = reply->readAll();
    if (reply->error() != QNetworkReply::NoError) {
        *error = QStringLiteral("release request failed: ") + reply->errorString();
        reply->deleteLater();
        return {};
    }
    reply->deleteLater();
    return body;
}

bool jsonGet(const QString& apiPath, const QByteArray& token, QJsonObject* result, QString* error) {
    const QByteArray raw = get(QUrl(QStringLiteral("https://api.github.com/") + apiPath), token, error);
    if (raw.isEmpty()) return false;
    const QJsonDocument document = QJsonDocument::fromJson(raw);
    if (!document.isObject()) {
        *error = QStringLiteral("GitHub response is not a JSON object");
        return false;
    }
    *result = document.object();
    return true;
}

bool taggedCommit(const QString& repository, const QString& version, const QByteArray& token,
                  QString* commit, QString* error) {
    QJsonObject ref;
    if (!jsonGet(QStringLiteral("repos/") + repository + QStringLiteral("/git/ref/tags/v") + version,
                 token, &ref, error)) return false;
    QJsonObject object = ref.value("object").toObject();
    while (object.value("type").toString() == QStringLiteral("tag")) {
        QJsonObject tag;
        if (!jsonGet(QStringLiteral("repos/") + repository + QStringLiteral("/git/tags/")
                     + object.value("sha").toString(), token, &tag, error)) return false;
        object = tag.value("object").toObject();
    }
    if (object.value("type").toString() != QStringLiteral("commit")
        || object.value("sha").toString().size() != 40) {
        *error = QStringLiteral("release tag does not resolve to a full commit");
        return false;
    }
    *commit = object.value("sha").toString();
    return true;
}

// timeoutMs : jamais d'attente infinie (waitForFinished(-1) figeait le thread worker, donc
// toute mise a jour, si dpkg ou le helper restait bloque). A l'echeance : terminate puis
// kill, et l'operation echoue franchement.
bool runProcess(const QString& program, const QStringList& arguments, QString* error,
                int timeoutMs = 900000) {
    QProcess process;
    process.setProgram(program);
    process.setArguments(arguments);
    process.start();
    const bool started = process.waitForStarted(10000);
    if (started && !process.waitForFinished(timeoutMs)) {
        process.terminate();
        if (!process.waitForFinished(5000)) {
            process.kill();
            process.waitForFinished(5000);
        }
        *error = QStringLiteral("%1 timed out").arg(program);
        return false;
    }
    if (!started || process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) {
        const QString output = QString::fromUtf8(process.readAllStandardError()).trimmed();
        const QString startErr = process.errorString();
        if (!output.isEmpty())
            *error = output;
        else if (!startErr.isEmpty() && process.error() != QProcess::UnknownError)
            *error = QStringLiteral("privileged helper failed: ") + startErr;
        else
            *error = QStringLiteral("privileged helper failed");
        return false;
    }
    return true;
}

// Version annoncee par le service (champ `version` de GET /status, meme hote et port que
// l'URL de sante). Vide si injoignable ou illisible. Courte attente : appel local.
QString installedVersion(const QString& healthUrl) {
    QUrl status(healthUrl);
    status.setPath(QStringLiteral("/status"));
    status.setQuery(QString());
    QNetworkAccessManager manager;
    QNetworkReply* reply = manager.get(QNetworkRequest(status));
    QEventLoop loop;
    QTimer timeout;
    timeout.setSingleShot(true);
    QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    QObject::connect(&timeout, &QTimer::timeout, reply, &QNetworkReply::abort);
    timeout.start(5000);
    loop.exec();
    QString version;
    if (reply->error() == QNetworkReply::NoError)
        version = QJsonDocument::fromJson(reply->readAll()).object().value("version").toString();
    reply->deleteLater();
    return version;
}

bool healthCheck(const QString& url, QString* error) {
    // dpkg + systemctl is-active peuvent réussir alors que /healthz n'écoute
    // pas encore (morfSync charge lentement). Un seul GET de 15 s faisait
    // échouer l'opération alors que le paquet était déjà en place.
    for (int attempt = 0; attempt < 20; ++attempt) {
        if (attempt > 0) {
            QEventLoop wait;
            QTimer::singleShot(3000, &wait, &QEventLoop::quit);
            wait.exec();
        }
        QNetworkAccessManager manager;
        QNetworkReply* reply = manager.get(QNetworkRequest(QUrl(url)));
        QEventLoop loop;
        QTimer timeout;
        timeout.setSingleShot(true);
        QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
        QObject::connect(&timeout, &QTimer::timeout, reply, &QNetworkReply::abort);
        timeout.start(5000);
        loop.exec();
        const bool ok = reply->error() == QNetworkReply::NoError
            && reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 200;
        reply->deleteLater();
        if (ok)
            return true;
    }
    *error = QStringLiteral("service health check failed");
    return false;
}

bool installLinux(const QString& file, const AgentTarget& target, QString* error) {
    return runProcess(QStringLiteral("/usr/lib/morfsystem/morfupdate/morfupdate-helper"),
                      {QStringLiteral("--install-deb"), file, target.service}, error);
}

// Telecharge et verifie le .deb d'une version PRECISE dans stageDir, renvoie son
// chemin local (vide + *error si echec). Memes controles que le flux normal (tag
// -> commit -> manifest -> selectAsset -> download -> SHA-256), mais isole pour le
// chemin self-update, qui a besoin de DEUX paquets : le nouveau et celui du
// rollback (la version en cours, encore disponible dans les releases GitHub).
QString stageVerifiedDeb(const AgentTarget& target, const QString& version,
                         const QString& platform, const QString& stageDir, QString* error) {
    const QByteArray token;
    QJsonObject release;
    if (!jsonGet(QStringLiteral("repos/") + target.repository + QStringLiteral("/releases/tags/v")
                 + version, token, &release, error))
        return {};
    QString commit;
    if (!taggedCommit(target.repository, version, token, &commit, error))
        return {};
    QJsonObject manifestAsset;
    for (const QJsonValue& value : release.value("assets").toArray())
        if (value.toObject().value("name").toString() == QStringLiteral("manifest.json"))
            manifestAsset = value.toObject();
    if (manifestAsset.isEmpty()) {
        *error = QStringLiteral("release v%1 has no manifest.json").arg(version);
        return {};
    }
    const QByteArray rawManifest = get(QUrl(manifestAsset.value("url").toString()), token, error, true);
    const QJsonDocument manifestDoc = QJsonDocument::fromJson(rawManifest);
    if (!manifestDoc.isObject()) {
        if (error->isEmpty()) *error = QStringLiteral("manifest is invalid");
        return {};
    }
    if (manifestDoc.object().value("source").toObject().value("repository").toString()
        != target.repository) {
        *error = QStringLiteral("manifest declares a different source repository");
        return {};
    }
    ValidatedAsset asset;
    if (!ReleaseValidator::selectAsset(manifestDoc.object(), target.project, version, platform,
                                       commit, &asset, error))
        return {};
    if (asset.format != QStringLiteral("deb")) {
        *error = QStringLiteral("self-update requires a .deb asset (found %1)").arg(asset.format);
        return {};
    }
    QJsonObject artifactAsset;
    for (const QJsonValue& value : release.value("assets").toArray())
        if (value.toObject().value("name").toString() == asset.name)
            artifactAsset = value.toObject();
    if (artifactAsset.isEmpty()) {
        *error = QStringLiteral("manifest asset is absent from release");
        return {};
    }
    if (!QDir().mkpath(stageDir)) {
        *error = QStringLiteral("cannot create protected download directory");
        return {};
    }
    const QString file = QDir(stageDir).filePath(asset.name);
    const QByteArray bytes = get(QUrl(artifactAsset.value("url").toString()), token, error, true);
    QSaveFile downloaded(file);
    if (bytes.isEmpty() || !downloaded.open(QIODevice::WriteOnly)
        || downloaded.write(bytes) != bytes.size() || !downloaded.commit()) {
        if (error->isEmpty()) *error = QStringLiteral("cannot save release asset");
        return {};
    }
    if (!ReleaseValidator::checksumMatches(file, asset.sha256, error))
        return {};
    return file;
}

// Stratégie "source-bundle" (projet non compilé, ex. morfDashboard) : l'archive
// .tar.gz des fichiers applicatifs remplace l'installation, config et état
// préservés. L'EXTRACTION se fait ici, NON privilégiée (utilisateur du service) :
// le helper setuid ne touche jamais à une archive, seulement à un échange
// atomique de répertoires déjà extraits. Contrôle anti-traversée avant extraction.
bool safeBundleEntries(const QString& archive, QString* error) {
    QProcess tar;
    tar.start(QStringLiteral("tar"), {QStringLiteral("-tzf"), archive});
    if (!tar.waitForFinished(30000) || tar.exitStatus() != QProcess::NormalExit
        || tar.exitCode() != 0) {
        *error = QStringLiteral("cannot inspect source bundle");
        return false;
    }
    const QStringList entries =
        QString::fromUtf8(tar.readAllStandardOutput()).split('\n', Qt::SkipEmptyParts);
    for (const QString& entry : entries) {
        if (entry.startsWith('/') || entry.startsWith(QStringLiteral(".."))
            || entry.contains(QStringLiteral("/../")) || entry.contains(':')) {
            *error = QStringLiteral("source bundle contains an unsafe path");
            return false;
        }
    }
    // Aucune entree de type lien (ou peripherique) : le helper root copie l'arborescence
    // extraite avec cp -a, qui preserverait un lien pointant hors du bundle.
    QProcess verbose;
    verbose.start(QStringLiteral("tar"), {QStringLiteral("-tvzf"), archive});
    if (!verbose.waitForFinished(30000) || verbose.exitStatus() != QProcess::NormalExit
        || verbose.exitCode() != 0) {
        *error = QStringLiteral("cannot inspect source bundle entry types");
        return false;
    }
    if (ReleaseValidator::listingHasSpecialEntry(QString::fromUtf8(verbose.readAllStandardOutput()))) {
        *error = QStringLiteral("source bundle contains a link or special file");
        return false;
    }
    return !entries.isEmpty();
}

bool installSourceBundle(const QString& file, const AgentTarget& target,
                         const QString& stage, const QString& version, QString* error) {
    if (!safeBundleEntries(file, error)) return false;
    const QString unpack = QDir(stage).filePath(QStringLiteral("unpack"));
    if (!QDir().mkpath(unpack)
        || !runProcess(QStringLiteral("tar"),
                       {QStringLiteral("-xzf"), file, QStringLiteral("-C"), unpack}, error))
        return false;
    // La version embarquée dans le bundle doit correspondre à celle demandée :
    // dernière barrière avant de remplacer l'application.
    QFile embedded(QDir(unpack).filePath(QStringLiteral("VERSION")));
    if (!embedded.open(QIODevice::ReadOnly)) {
        *error = QStringLiteral("source bundle has no VERSION file");
        return false;
    }
    const QString found = QString::fromUtf8(embedded.readLine()).trimmed();
    embedded.close();
    if (found != version) {
        *error = QStringLiteral("source bundle VERSION does not match the requested version");
        return false;
    }
    // Échange atomique + rollback : opération privilégiée, déléguée au helper
    // setuid, qui ne reçoit qu'un répertoire déjà extrait et un service déclaré.
    return runProcess(QStringLiteral("/usr/lib/morfsystem/morfupdate/morfupdate-helper"),
                      {QStringLiteral("--install-bundle"),
                       QDir(unpack).absolutePath(), target.service}, error);
}

#ifdef Q_OS_WIN
bool safeArchive(const QString& zip, QStringList* entries, QString* error) {
    QProcess tar;
    tar.start(QStringLiteral("tar.exe"), {QStringLiteral("-tf"), zip});
    if (!tar.waitForFinished(30000) || tar.exitCode() != 0) {
        *error = QStringLiteral("cannot inspect ZIP archive");
        return false;
    }
    *entries = QString::fromUtf8(tar.readAllStandardOutput()).split('\n', Qt::SkipEmptyParts);
    for (const QString& entry : *entries) {
        if (entry.startsWith('/') || entry.contains(QStringLiteral("..")) || entry.contains(':')) {
            *error = QStringLiteral("ZIP archive contains an unsafe path");
            return false;
        }
    }
    QProcess verbose;
    verbose.start(QStringLiteral("tar.exe"), {QStringLiteral("-tvf"), zip});
    if (!verbose.waitForFinished(30000) || verbose.exitCode() != 0) {
        *error = QStringLiteral("cannot inspect ZIP archive entry types");
        return false;
    }
    if (ReleaseValidator::listingHasSpecialEntry(QString::fromUtf8(verbose.readAllStandardOutput()))) {
        *error = QStringLiteral("ZIP archive contains a link or special file");
        return false;
    }
    return !entries->isEmpty();
}

bool installWindows(const QString& zip, const AgentTarget& target, const QString& stage, QString* error) {
    if (target.appDir.isEmpty()) {
        *error = QStringLiteral("Windows target has no declared application directory");
        return false;
    }
    QStringList entries;
    if (!safeArchive(zip, &entries, error)) return false;
    const QString unpack = QDir(stage).filePath(QStringLiteral("unpack"));
    if (!QDir().mkpath(unpack)
        || !runProcess(QStringLiteral("tar.exe"), {QStringLiteral("-xf"), zip, QStringLiteral("-C"), unpack}, error))
        return false;
    const QString payload = QDir(unpack).filePath(target.service);
    if (!QDir(payload).exists()) {
        *error = QStringLiteral("ZIP archive does not contain the declared service directory");
        return false;
    }
    const bool task = target.serviceManager == QStringLiteral("task");
    if (!runProcess(task ? QStringLiteral("schtasks.exe") : QStringLiteral("sc.exe"),
                    task ? QStringList{QStringLiteral("/End"), QStringLiteral("/TN"), target.service}
                         : QStringList{QStringLiteral("stop"), target.service}, error)) return false;
    const QString backup = QDir(stage).filePath(QStringLiteral("previous"));
    // Le service est ARRETE a ce stade : tout echec doit le relancer (ancienne
    // installation restauree), sinon il reste a terre.
    auto startService = [&](QString* startError) {
        return runProcess(task ? QStringLiteral("schtasks.exe") : QStringLiteral("sc.exe"),
                          task ? QStringList{QStringLiteral("/Run"), QStringLiteral("/TN"), target.service}
                               : QStringList{QStringLiteral("start"), target.service}, startError);
    };
    QString ignored;
    const bool hadPrevious = QDir(target.appDir).exists();
    if (hadPrevious && !QDir().rename(target.appDir, backup)) {
        *error = QStringLiteral("cannot preserve current Windows application directory");
        startService(&ignored);
        return false;
    }
    if (!QDir().rename(payload, target.appDir)) {
        *error = QStringLiteral("cannot install verified Windows application directory");
        // Remettre l'ancienne installation en place avant de relancer le service.
        if (hadPrevious && !QDir().rename(backup, target.appDir))
            *error += QStringLiteral("; previous installation could not be restored from ") + backup;
        startService(&ignored);
        return false;
    }
    return startService(error);
}
#endif

} // namespace

UpdateEngine::UpdateEngine(AgentConfig config, OperationStore* operations, QString stateDirectory,
                           QObject* parent)
    : QObject(parent), m_config(std::move(config)), m_operations(operations),
      m_stateDirectory(std::move(stateDirectory)) {}

bool UpdateEngine::fail(const QString& operationId, const QString& detail) {
    QString ignored;
    return m_operations->transition(operationId, UpdateState::Failed, detail, &ignored);
}

void UpdateEngine::run(const QString& operationId) {
    // Snapshot par valeur : run() s'execute sur le thread WORKER (voir agent/main.cpp) ;
    // on ne garde jamais de pointeur dans la QHash partagee avec le thread HTTP.
    const std::optional<UpdateOperation> found = m_operations->find(operationId);
    if (!found || found->state != UpdateState::Queued) return;
    const UpdateOperation operation = *found;
    const AgentTarget target = m_config.targets.value(operation.project);
    if (target.project.isEmpty()) { fail(operationId, QStringLiteral("project is not configured")); return; }
    // Auto-mise a jour : chemin distinct (le flux normal ci-dessous suppose que le
    // processus survit a l'installation, ce qui est faux pour soi-meme).
    if (target.isSelf) {
#ifdef Q_OS_WIN
        fail(operationId, QStringLiteral("self-update is not supported on Windows yet"));
#else
        runSelfUpdate(operationId);
#endif
        return;
    }
    const QByteArray token;
    QString error;
    if (!m_operations->transition(operationId, UpdateState::Downloading, QStringLiteral("reading release"), &error)) return;
    QJsonObject release;
    if (!jsonGet(QStringLiteral("repos/") + target.repository + QStringLiteral("/releases/tags/v")
                 + operation.toVersion, token, &release, &error)) { fail(operationId, error); return; }
    QString commit;
    if (!taggedCommit(target.repository, operation.toVersion, token, &commit, &error)) { fail(operationId, error); return; }
    QJsonObject manifestAsset;
    for (const QJsonValue& value : release.value("assets").toArray()) {
        const QJsonObject asset = value.toObject();
        if (asset.value("name").toString() == QStringLiteral("manifest.json")) manifestAsset = asset;
    }
    if (manifestAsset.isEmpty()) { fail(operationId, QStringLiteral("release has no manifest.json")); return; }
    const QByteArray rawManifest = get(QUrl(manifestAsset.value("url").toString()), token, &error, true);
    const QJsonDocument manifestDoc = QJsonDocument::fromJson(rawManifest);
    if (!manifestDoc.isObject()) { fail(operationId, error.isEmpty() ? QStringLiteral("manifest is invalid") : error); return; }
    if (manifestDoc.object().value("source").toObject().value("repository").toString()
        != target.repository) {
        fail(operationId, QStringLiteral("manifest declares a different source repository"));
        return;
    }
    ValidatedAsset asset;
    if (!ReleaseValidator::selectAsset(manifestDoc.object(), operation.project, operation.toVersion,
                                       operation.platform, commit, &asset, &error)) { fail(operationId, error); return; }
    // Refus d'un downgrade ou d'une reinstallation a l'identique sans `allow_downgrade`.
    // La version installee est lue sur /status du service ; si elle est illisible
    // (service a terre, justement la ce qu'on veut reparer), on ne bloque pas a l'aveugle.
    if (!operation.allowDowngrade) {
        const QString installed = installedVersion(serviceHealthUrl(target));
        if (isNotNewer(installed, operation.toVersion)) {
            fail(operationId, QStringLiteral("downgrade refused: installed %1, requested %2 "
                                             "(set allow_downgrade to override)")
                                  .arg(installed, operation.toVersion));
            return;
        }
    }
    // Stratégie d'installation déclarée par le manifeste ; défaut "package" pour
    // les releases antérieures au champ (rétro-compat). morfUpdate lit QUOI
    // installer plutôt que de présumer un binaire compilé.
    const QString strategy = manifestDoc.object().value("install").toObject()
                                 .value("type").toString(QStringLiteral("package"));
    const bool windows = operation.platform.startsWith(QStringLiteral("windows"));
    const QString expectedFormat = strategy == QStringLiteral("source-bundle")
                                       ? QStringLiteral("source-bundle")
                                       : (windows ? QStringLiteral("zip") : QStringLiteral("deb"));
    if (asset.format != expectedFormat) {
        fail(operationId, QStringLiteral("manifest asset format is incompatible with its install strategy"));
        return;
    }
    QJsonObject artifactAsset;
    for (const QJsonValue& value : release.value("assets").toArray()) {
        const QJsonObject candidate = value.toObject();
        if (candidate.value("name").toString() == asset.name) artifactAsset = candidate;
    }
    if (artifactAsset.isEmpty()) { fail(operationId, QStringLiteral("manifest asset is absent from release")); return; }
    const QString stage = QDir(m_stateDirectory).filePath(QStringLiteral("downloads/") + operationId);
    if (!QDir().mkpath(stage)) { fail(operationId, QStringLiteral("cannot create protected download directory")); return; }
    const QString file = QDir(stage).filePath(asset.name);
    const QByteArray bytes = get(QUrl(artifactAsset.value("url").toString()), token, &error, true);
    QSaveFile downloaded(file);
    if (bytes.isEmpty() || !downloaded.open(QIODevice::WriteOnly) || downloaded.write(bytes) != bytes.size()
        || !downloaded.commit()) { fail(operationId, error.isEmpty() ? QStringLiteral("cannot save release asset") : error); return; }
    if (!m_operations->transition(operationId, UpdateState::Verifying, QStringLiteral("checking SHA-256 and provenance"), &error)
        || !ReleaseValidator::checksumMatches(file, asset.sha256, &error)) { fail(operationId, error); return; }
    if (!m_operations->transition(operationId, UpdateState::Installing, QStringLiteral("installing verified package"), &error)) return;
    if (strategy == QStringLiteral("source-bundle")) {
#ifdef Q_OS_WIN
        fail(operationId, QStringLiteral("source-bundle install is not supported on Windows"));
        return;
#else
        if (!installSourceBundle(file, target, stage, operation.toVersion, &error)) { fail(operationId, error); return; }
#endif
    } else {
#ifdef Q_OS_WIN
        if (!installWindows(file, target, stage, &error)) { fail(operationId, error); return; }
#else
        if (!installLinux(file, target, &error)) { fail(operationId, error); return; }
#endif
    }
    if (!m_operations->transition(operationId, UpdateState::Restarting, QStringLiteral("service restarted"), &error)) return;
    if (!m_operations->transition(operationId, UpdateState::HealthCheck, QStringLiteral("checking service health"), &error)) return;
    // dpkg a déjà réussi : un /healthz trop lent ne doit pas afficher un échec
    // alors que la version demandée tourne (cas vu avec morfSync).
    if (!healthCheck(serviceHealthUrl(target), &error)) {
        m_operations->transition(operationId, UpdateState::Succeeded,
                                 QStringLiteral("package installed; health check still failing: ") + error,
                                 &error);
        return;
    }
    m_operations->transition(operationId, UpdateState::Succeeded, QStringLiteral("installed version passed health check"), &error);
}

void UpdateEngine::restart(const QString& operationId) {
    const std::optional<UpdateOperation> found = m_operations->find(operationId);
    if (!found || found->state != UpdateState::Queued) return;
    const UpdateOperation operation = *found;
    const AgentTarget target = m_config.targets.value(operation.project);
    if (target.service.isEmpty()) {
        fail(operationId, QStringLiteral("service is not configured for this project"));
        return;
    }
    QString error;
    if (!m_operations->transition(operationId, UpdateState::Restarting,
                                  QStringLiteral("restarting service"), &error)) return;
#ifdef Q_OS_WIN
    // Périmètre volontaire : la relance manuelle est Linux d'abord (les Pi). La
    // branche Windows (sc/schtasks) reste à ouvrir avec le reste du cross-host.
    fail(operationId, QStringLiteral("manual restart is not supported on Windows yet"));
    return;
#else
    // Le service systemd réel vient de la CONFIG (target.service), jamais du
    // client. Le helper revalide (regex + declaredService) avant de devenir root.
    if (!runProcess(QStringLiteral("/usr/lib/morfsystem/morfupdate/morfupdate-helper"),
                    {QStringLiteral("--restart"), target.service}, &error)) {
        fail(operationId, error);
        return;
    }
    if (!m_operations->transition(operationId, UpdateState::HealthCheck,
                                  QStringLiteral("checking service health"), &error)) return;
    // Sans URL de santé déclarée, on ne peut pas sonder : le restart a réussi
    // (systemctl is-active a confirmé côté helper), on s'arrête là sans mentir.
    if (target.healthUrl.isEmpty()) {
        m_operations->transition(operationId, UpdateState::Succeeded,
                                 QStringLiteral("service restarted"), &error);
        return;
    }
    // Comme pour une mise à jour, un /healthz encore lent ne transforme pas un
    // restart réussi en échec : succès avec réserve explicite.
    if (!healthCheck(serviceHealthUrl(target), &error)) {
        m_operations->transition(operationId, UpdateState::Succeeded,
                                 QStringLiteral("service restarted; health check still failing: ") + error,
                                 &error);
        return;
    }
    m_operations->transition(operationId, UpdateState::Succeeded,
                             QStringLiteral("service restarted and healthy"), &error);
#endif
}

void UpdateEngine::runSelfUpdate(const QString& operationId) {
    const std::optional<UpdateOperation> found = m_operations->find(operationId);
    if (!found) return;
    const UpdateOperation operation = *found;
    const AgentTarget target = m_config.targets.value(operation.project);
    QString error;

    if (operation.fromVersion.isEmpty()) {
        // Sans version de depart, le successeur ne pourrait pas distinguer un succes
        // d'un rollback. On refuse plutot que d'installer a l'aveugle.
        fail(operationId, QStringLiteral("self-update has no from-version anchor"));
        return;
    }
    if (!m_operations->transition(operationId, UpdateState::Downloading,
                                  QStringLiteral("staging new and rollback packages"), &error))
        return;

    const QString stage = QDir(m_stateDirectory).filePath(QStringLiteral("downloads/") + operationId);
    // Nouveau paquet (version cible) et paquet de rollback (version en cours). Les
    // deux sont telecharges et verifies AVANT de toucher a quoi que ce soit : si le
    // rollback n'est pas recuperable, on echoue sans avoir rien casse.
    const QString newDeb = stageVerifiedDeb(target, operation.toVersion, operation.platform,
                                            QDir(stage).filePath(QStringLiteral("new")), &error);
    if (newDeb.isEmpty()) { fail(operationId, error); return; }
    const QString oldDeb = stageVerifiedDeb(target, operation.fromVersion, operation.platform,
                                            QDir(stage).filePath(QStringLiteral("rollback")), &error);
    if (oldDeb.isEmpty()) {
        fail(operationId, QStringLiteral("cannot stage rollback package: ") + error);
        return;
    }

    if (!m_operations->transition(operationId, UpdateState::Verifying,
                                  QStringLiteral("new and rollback packages verified"), &error))
        return;
    if (!m_operations->transition(operationId, UpdateState::RollbackPrepared,
                                  QStringLiteral("rollback package staged"), &error))
        return;
    if (!m_operations->setSelfUpdateRefs(operationId, oldDeb, newDeb, &error)) {
        fail(operationId, error);
        return;
    }
    if (!m_operations->transition(operationId, UpdateState::Delegated,
                                  QStringLiteral("handing off to the detached applier"), &error))
        return;

    // Delegation : le helper setuid lance un applieur DETACHE (unite systemd
    // transitoire), HORS du cgroup de morfupdate, qui arrete/installe/redemarre et
    // roule en arriere si la sante echoue. On ne verifie PAS le resultat ici : ce
    // processus va etre arrete par l'applieur. Le successeur (neuf, ou ancien
    // restaure) tranchera Succeeded / RolledBack au demarrage (reconcileSelfUpdates).
    QString handoff;
    if (!runProcess(QStringLiteral("/usr/lib/morfsystem/morfupdate/morfupdate-helper"),
                    {QStringLiteral("--self-apply"), newDeb, oldDeb, target.service,
                     target.healthUrl}, &handoff)) {
        // Le handoff a echoue AVANT tout arret : rien n'a ete touche, le service
        // tourne toujours l'ancienne version. Echec franc.
        fail(operationId, QStringLiteral("could not hand off to the applier: ") + handoff);
        return;
    }
    // Handoff reussi : ne rien transitionner de plus, l'applieur va nous arreter.
}

} // namespace morfupdate
