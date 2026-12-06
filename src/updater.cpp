#include "updater.h"

#include <QClipboard>
#include <QCoreApplication>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QGuiApplication>
#include <QLocale>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QProcess>
#include <QSettings>
#include <QStandardPaths>
#include <QTemporaryFile>
#include <QUrl>

namespace mf {

namespace {

const char *kLatestUrl = "https://api.github.com/repos/StuartW-Source/micforge/releases/latest";
constexpr int kFirstCheckMs = 20000;
constexpr qint64 kCheckEverySecs = 24 * 3600;

bool folderWritable(const QString &dir) {
    QTemporaryFile probe(dir + "/.micforge-write-test-XXXXXX");
    return probe.open();
}

QString platformSuffix() {
#ifdef _WIN32
    return QStringLiteral("windows-x64.zip");
#else
    return {};
#endif
}

// The Windows update step (PowerShell, runs after MicForge has closed). Copies rather than renames the
// program folder, so an Explorer window open on it can't block the update. Keeps a backup until the new
// version has started, and restores it if anything fails.
const char *kUpdateScript = R"PS(param([int]$WaitPid, [string]$Src, [string]$Dst, [string]$Log)
function Note($m) { Add-Content -Path $Log -Value ("{0:s} {1}" -f (Get-Date), $m) }
Set-Location $env:TEMP
$bak = "$Dst.previous"
$exe = Join-Path $Dst 'micforge.exe'
try {
  for ($i = 0; $i -lt 60 -and (Get-Process -Id $WaitPid -ErrorAction SilentlyContinue); $i++) { Start-Sleep -Milliseconds 500 }
  if (Get-Process -Id $WaitPid -ErrorAction SilentlyContinue) { Note "MicForge didn't close; update cancelled"; exit 1 }
  Start-Sleep -Milliseconds 700
  if (Test-Path $bak) { Remove-Item -Recurse -Force $bak }
  Copy-Item -Recurse -Force -Path $Dst -Destination $bak
  Note "backup made: $bak"
  Copy-Item -Recurse -Force -Path (Join-Path $Src '*') -Destination $Dst
  if (-not (Test-Path $exe)) { throw "the new version is incomplete" }
  Note "new version copied to $Dst"
  Start-Process -FilePath $exe
  Start-Sleep -Seconds 8
  Remove-Item -Recurse -Force $bak -ErrorAction SilentlyContinue
  Remove-Item -Recurse -Force (Split-Path $Src -Parent) -ErrorAction SilentlyContinue
  Note "done"
} catch {
  Note ("update failed: " + $_)
  if (Test-Path $bak) {
    Copy-Item -Recurse -Force -Path (Join-Path $bak '*') -Destination $Dst
    Note "previous version restored"
  }
  if (Test-Path $exe) { Start-Process -FilePath $exe }
}
)PS";

} // namespace

Updater::Updater(const QString &currentVersion, bool enabled, QObject *parent)
    : QObject(parent), m_net(new QNetworkAccessManager(this)), m_current(updatecheck::Version::parse(currentVersion)) {
    // Test aids, honoured only with a test release address: pretend to be an older version (to be offered an
    // "update" to this build), and allow a local http server.
    m_testing = qEnvironmentVariableIsSet("MICFORGE_UPDATE_URL");
    if (m_testing && qEnvironmentVariableIsSet("MICFORGE_UPDATE_CURRENT"))
        m_current = updatecheck::Version::parse(qEnvironmentVariable("MICFORGE_UPDATE_CURRENT"));
    const QString appDir = QCoreApplication::applicationDirPath();
#ifdef _WIN32
    const bool windows = true;
#else
    const bool windows = false;
#endif
    m_kind = updatecheck::installKind(appDir, windows, windows && folderWritable(appDir), QDir::homePath());
    // The test instance only checks when pointed at a test release; safe mode never checks.
    const bool testInstance = qEnvironmentVariableIsSet("MICFORGE_TEST");
    m_enabled = enabled && (!testInstance || qEnvironmentVariableIsSet("MICFORGE_UPDATE_URL"));

    QSettings s;
    m_asked = s.contains("updates/autoCheck");
    m_autoCheck = s.value("updates/autoCheck", false).toBool();
    m_skip = s.value("updates/skip").toString();
    m_lastCheck = s.value("updates/lastCheck", 0).toLongLong();
    // Just updated by the Windows update step?
    const QString installing = s.value("updates/installing").toString();
    if (!installing.isEmpty()) {
        s.remove("updates/installing");
        if (installing == m_current.toString()) m_justUpdated = tr("Updated to MicForge %1.").arg(installing);
        else m_justUpdated = tr("The update to %1 didn't complete; you're still on %2. The update log is in %3.")
                                 .arg(installing, m_current.toString(),
                                      QDir::toNativeSeparators(QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) + "/update.log"));
        qInfo("updates: %s", qPrintable(m_justUpdated));
    }
    // Leftovers from an earlier download or install (the update step can't remove the folder its own script
    // is in): nothing is in progress at start-up, so clear them.
    QDir(QStandardPaths::writableLocation(QStandardPaths::TempLocation) + "/MicForge-update").removeRecursively();
    connect(&m_timer, &QTimer::timeout, this, &Updater::schedule);
    m_timer.setInterval(3600 * 1000); // look once an hour whether a day has passed
    if (m_enabled && m_autoCheck) {
        QTimer::singleShot(kFirstCheckMs, this, &Updater::schedule);
        m_timer.start();
    }
}

Updater::~Updater() = default;

void Updater::setAutoCheck(bool on) {
    if (!m_enabled) return;
    const bool changedValue = on != m_autoCheck || !m_asked;
    m_autoCheck = on;
    m_asked = true;
    QSettings().setValue("updates/autoCheck", on);
    if (on) {
        m_timer.start();
        if (changedValue) QTimer::singleShot(1000, this, &Updater::schedule);
    } else {
        m_timer.stop();
    }
    emit changed();
}

bool Updater::showNotice() const {
    return m_release.valid && m_current < m_release.version && m_release.version.toString() != m_skip
        && (m_state == "available" || m_state == "downloading" || m_state == "ready" || m_state == "error");
}

bool Updater::canInstall() const {
    return m_kind == updatecheck::InstallKind::WindowsPortable && !m_release.assetUrl.isEmpty() && !m_release.sha256.isEmpty();
}

QString Updater::howToUpdate() const {
    using K = updatecheck::InstallKind;
    switch (m_kind) {
    case K::WindowsPortable:
        return m_release.sha256.isEmpty() || m_release.assetUrl.isEmpty()
            ? tr("This release has no verified Windows download yet: get it from the release page.")
            : tr("MicForge can download and install it for you. Your settings are kept.");
    case K::WindowsReadOnly: return tr("MicForge can't write to its own folder, so download the new version from the release page and replace this folder.");
    case K::LinuxPackage: return tr("Update it with your package manager, for example:");
    case K::LinuxLocal: return tr("Download the new source and run install.sh again.");
    case K::Development: return tr("This is a development build: pull the latest code and rebuild.");
    }
    return {};
}

QString Updater::updateCommand() const {
    return m_kind == updatecheck::InstallKind::LinuxPackage ? QStringLiteral("paru -Syu micforge") : QString();
}

QString Updater::lastChecked() const {
    if (m_lastCheck <= 0) return tr("never");
    return QLocale().toString(QDateTime::fromSecsSinceEpoch(m_lastCheck), QLocale::ShortFormat);
}

void Updater::setState(const QString &s, const QString &msg) {
    m_state = s;
    m_message = msg;
    emit changed();
}

void Updater::schedule() {
    if (!m_enabled || !m_autoCheck) return;
    if (QDateTime::currentSecsSinceEpoch() - m_lastCheck < kCheckEverySecs && m_release.valid) return;
    check(false);
}

void Updater::checkNow() { check(true); }

void Updater::check(bool manual) {
    if (!m_enabled || m_state == "checking" || m_state == "downloading" || m_state == "installing") return;
    m_manual = manual;
    const QString url = qEnvironmentVariableIsSet("MICFORGE_UPDATE_URL") ? qEnvironmentVariable("MICFORGE_UPDATE_URL") : QString(kLatestUrl);
    QNetworkRequest req{QUrl(url)};
    req.setHeader(QNetworkRequest::UserAgentHeader, QStringLiteral("MicForge-update-check"));
    req.setRawHeader("Accept", "application/vnd.github+json");
    req.setTransferTimeout(15000);
    m_reply = m_net->get(req);
    connect(m_reply, &QNetworkReply::finished, this, &Updater::onCheckFinished);
    setState("checking", tr("Checking for updates…"));
}

void Updater::onCheckFinished() {
    QNetworkReply *reply = m_reply;
    if (!reply) return;
    reply->deleteLater();
    m_lastCheck = QDateTime::currentSecsSinceEpoch();
    QSettings().setValue("updates/lastCheck", m_lastCheck);
    if (reply->error() != QNetworkReply::NoError) {
        qInfo("updates: check failed: %s", qPrintable(reply->errorString()));
        // Quiet for automatic checks (offline is normal); say so when the user asked.
        setState(m_manual ? "error" : "idle", m_manual ? tr("Couldn't check for updates (no connection to GitHub).") : QString());
        return;
    }
    const auto rel = updatecheck::parseRelease(reply->readAll(), platformSuffix(), m_testing && qEnvironmentVariableIsSet("MICFORGE_UPDATE_ALLOW_HTTP"));
    if (!rel.valid) {
        setState(m_manual ? "error" : "idle", m_manual ? tr("Couldn't read the update information.") : QString());
        return;
    }
    m_release = rel;
    if (m_current < rel.version) {
        qInfo("updates: MicForge %s is available (this is %s)", qPrintable(rel.version.toString()), qPrintable(m_current.toString()));
        if (m_manual && rel.version.toString() == m_skip) { m_skip.clear(); QSettings().remove("updates/skip"); }
        setState("available", tr("MicForge %1 is available (you have %2).").arg(rel.version.toString(), m_current.toString()));
    } else {
        setState("upToDate", tr("You have the latest version (%1).").arg(m_current.toString()));
    }
}

void Updater::skipThisVersion() {
    if (!m_release.valid) return;
    m_skip = m_release.version.toString();
    QSettings().setValue("updates/skip", m_skip);
    emit changed();
}

void Updater::openReleasePage() {
    const QString page = m_release.pageUrl.isEmpty() ? QStringLiteral("https://github.com/StuartW-Source/micforge/releases/latest") : m_release.pageUrl;
    QDesktopServices::openUrl(QUrl(page));
}

void Updater::copyCommand() {
    if (auto *cb = QGuiApplication::clipboard()) cb->setText(updateCommand());
}

void Updater::download() {
    if (!canInstall()) { openReleasePage(); return; }
    if (m_state == "downloading" || m_state == "installing") return;
    const QString dir = QStandardPaths::writableLocation(QStandardPaths::TempLocation) + "/MicForge-update";
    QDir(dir).removeRecursively();
    QDir().mkpath(dir);
    m_zipPath = dir + "/" + m_release.assetName;
    m_file = std::make_unique<QFile>(m_zipPath);
    if (!m_file->open(QIODevice::WriteOnly)) { setState("error", tr("Couldn't save the download (%1).").arg(m_file->errorString())); return; }
    m_hash = std::make_unique<QCryptographicHash>(QCryptographicHash::Sha256);
    QNetworkRequest req{QUrl(m_release.assetUrl)};
    req.setHeader(QNetworkRequest::UserAgentHeader, QStringLiteral("MicForge-update-check"));
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy); // never https -> http
    req.setTransferTimeout(60000);
    m_reply = m_net->get(req);
    connect(m_reply, &QNetworkReply::readyRead, this, &Updater::onDownloadData);
    connect(m_reply, &QNetworkReply::downloadProgress, this, [this](qint64 got, qint64 total) {
        m_progress = total > 0 ? double(got) / double(total) : (m_release.assetSize > 0 ? double(got) / double(m_release.assetSize) : 0);
        emit changed();
    });
    connect(m_reply, &QNetworkReply::finished, this, &Updater::onDownloadFinished);
    m_progress = 0;
    qInfo("updates: downloading %s", qPrintable(m_release.assetUrl));
    setState("downloading", tr("Downloading MicForge %1…").arg(m_release.version.toString()));
}

void Updater::onDownloadData() {
    if (!m_reply || !m_file) return;
    const QByteArray chunk = m_reply->readAll();
    m_hash->addData(chunk);
    m_file->write(chunk);
}

void Updater::onDownloadFinished() {
    QNetworkReply *reply = m_reply;
    if (!reply) return;
    onDownloadData();
    reply->deleteLater();
    m_file->close();
    const qint64 size = m_file->size();
    if (reply->error() != QNetworkReply::NoError) {
        qInfo("updates: download failed: %s", qPrintable(reply->errorString()));
        setState("error", tr("The download failed (%1). Try again later.").arg(reply->errorString()));
        return;
    }
    const QString digest = QString::fromLatin1(m_hash->result().toHex());
    if ((m_release.assetSize > 0 && size != m_release.assetSize) || digest != m_release.sha256) {
        qWarning("updates: download doesn't match the release (size %lld, sha256 %s, expected %s)", size, qPrintable(digest), qPrintable(m_release.sha256));
        QFile::remove(m_zipPath);
        setState("error", tr("The download didn't match the published checksum, so it wasn't used. Try again later."));
        return;
    }
    qInfo("updates: download verified (SHA-256 %s)", qPrintable(digest));
    // Unpack with Windows' own tar (Windows 10 and later), next to the download.
    m_unpacked = QFileInfo(m_zipPath).path() + "/unpacked";
    QDir().mkpath(m_unpacked);
    auto *tar = new QProcess(this);
    connect(tar, &QProcess::finished, this, [this, tar](int code, QProcess::ExitStatus st) {
        tar->deleteLater();
        QString found;
        QDirIterator it(m_unpacked, {"micforge.exe"}, QDir::Files, QDirIterator::Subdirectories);
        if (it.hasNext()) found = QFileInfo(it.next()).path();
        if (st != QProcess::NormalExit || code != 0 || found.isEmpty()) {
            setState("error", tr("Couldn't unpack the update."));
            return;
        }
        m_unpacked = found;
        setState("ready", tr("MicForge %1 is ready to install. MicForge restarts (a few seconds without processing).").arg(m_release.version.toString()));
    });
    tar->start(QDir::fromNativeSeparators(qEnvironmentVariable("SystemRoot", "C:/Windows")) + "/System32/tar.exe",
               {"-xf", QDir::toNativeSeparators(m_zipPath), "-C", QDir::toNativeSeparators(m_unpacked)});
    setState("downloading", tr("Unpacking…"));
}

void Updater::install() {
    if (m_state != "ready" || m_unpacked.isEmpty()) return;
    const QString dir = QFileInfo(m_zipPath).path();
    const QString script = dir + "/micforge-update.ps1";
    QFile f(script);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Text) || f.write(kUpdateScript) < 0) {
        setState("error", tr("Couldn't prepare the update."));
        return;
    }
    f.close();
    const QString log = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) + "/update.log";
    QDir().mkpath(QFileInfo(log).path());
    const QStringList args{"-NoProfile", "-ExecutionPolicy", "Bypass", "-WindowStyle", "Hidden", "-File", QDir::toNativeSeparators(script),
                           "-WaitPid", QString::number(QCoreApplication::applicationPid()),
                           "-Src", QDir::toNativeSeparators(m_unpacked),
                           "-Dst", QDir::toNativeSeparators(QCoreApplication::applicationDirPath()),
                           "-Log", QDir::toNativeSeparators(log)};
    if (!QProcess::startDetached("powershell.exe", args)) {
        setState("error", tr("Couldn't start the update."));
        return;
    }
    QSettings().setValue("updates/installing", m_release.version.toString());
    qInfo("updates: installing %s; MicForge closes and the update step restarts it (log: %s)", qPrintable(m_release.version.toString()), qPrintable(log));
    setState("installing", tr("Installing… MicForge will restart."));
    emit quitRequested();
}

} // namespace mf
