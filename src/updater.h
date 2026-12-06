// In-app update notifications and (on Windows) self-update. See docs/ROADMAP.md ("In-app update ...").
//
// Privacy: nothing is contacted until the user agrees (once, in a notice). Then GitHub's public "latest release"
// endpoint is asked 20 s after start and once a day; the request carries no personal data (a generic
// User-Agent, no identifiers). Settings: updates/autoCheck (unset = not asked yet), updates/skip (a version the
// user chose to skip), updates/lastCheck.
//
// Windows (an unzipped folder MicForge can write to): download the release zip, verify its size and the SHA-256
// GitHub publishes, unpack it, then a small PowerShell step waits for MicForge to close, swaps the folders,
// starts the new version, and puts the old folder back if the new one is broken. Settings live elsewhere
// (%APPDATA%), so they're kept. Linux: the package manager owns the install, so MicForge only tells the user.
//
// Testing: MICFORGE_UPDATE_URL=<url of a release JSON> replaces GitHub (also works in the test instance); with it,
// MICFORGE_UPDATE_CURRENT=<version> pretends to be that version and MICFORGE_UPDATE_ALLOW_HTTP allows a local server.
#pragma once

#include "updatecheck.h"

#include <QCryptographicHash>
#include <QFile>
#include <QObject>
#include <QPointer>
#include <QTimer>

#include <memory>

class QNetworkAccessManager;
class QNetworkReply;

namespace mf {

class Updater : public QObject {
    Q_OBJECT
    // idle | checking | upToDate | available | downloading | ready | installing | error
    Q_PROPERTY(QString state READ state NOTIFY changed)
    Q_PROPERTY(bool askPermission READ askPermission NOTIFY changed)   // show the one-time question
    Q_PROPERTY(bool autoCheck READ autoCheck WRITE setAutoCheck NOTIFY changed)
    Q_PROPERTY(QString currentVersion READ currentVersion CONSTANT)
    Q_PROPERTY(QString latestVersion READ latestVersion NOTIFY changed)
    Q_PROPERTY(QString notes READ notes NOTIFY changed)               // Markdown
    Q_PROPERTY(QString pageUrl READ pageUrl NOTIFY changed)
    Q_PROPERTY(bool showNotice READ showNotice NOTIFY changed)         // an update the user hasn't skipped
    Q_PROPERTY(bool canInstall READ canInstall NOTIFY changed)         // this copy can update itself
    Q_PROPERTY(QString howToUpdate READ howToUpdate NOTIFY changed)    // plain English when it can't
    Q_PROPERTY(QString updateCommand READ updateCommand NOTIFY changed) // e.g. "paru -Syu micforge"
    Q_PROPERTY(double progress READ progress NOTIFY changed)           // 0..1 while downloading
    Q_PROPERTY(QString message READ message NOTIFY changed)            // status or error, plain English
    Q_PROPERTY(QString lastChecked READ lastChecked NOTIFY changed)
    Q_PROPERTY(QString justUpdated READ justUpdated NOTIFY changed)   // "Updated to MicForge X." once after updating

public:
    explicit Updater(const QString &currentVersion, bool enabled, QObject *parent = nullptr);
    ~Updater() override;

    QString state() const { return m_state; }
    bool askPermission() const { return m_enabled && !m_asked; }
    bool autoCheck() const { return m_autoCheck; }
    void setAutoCheck(bool on);
    QString currentVersion() const { return m_current.toString(); }
    QString latestVersion() const { return m_release.valid ? m_release.version.toString() : QString(); }
    QString notes() const { return m_release.notes; }
    QString pageUrl() const { return m_release.pageUrl; }
    bool showNotice() const;
    bool canInstall() const;
    QString howToUpdate() const;
    QString updateCommand() const;
    double progress() const { return m_progress; }
    QString message() const { return m_message; }
    QString lastChecked() const;

    QString justUpdated() const { return m_justUpdated; }
    Q_INVOKABLE void dismissJustUpdated() { m_justUpdated.clear(); emit changed(); }
    Q_INVOKABLE void checkNow();
    Q_INVOKABLE void skipThisVersion();
    Q_INVOKABLE void download();        // Windows: fetch and verify; then install()
    Q_INVOKABLE void install();         // Windows: hand over to the update step and quit
    Q_INVOKABLE void openReleasePage();
    Q_INVOKABLE void copyCommand();

signals:
    void changed();
    void quitRequested(); // the update step takes over: quit MicForge normally

private:
    void setState(const QString &s, const QString &msg = {});
    void onCheckFinished();
    void onDownloadData();
    void onDownloadFinished();
    void schedule();
    void check(bool manual);

    QNetworkAccessManager *m_net = nullptr;
    QPointer<QNetworkReply> m_reply;
    QTimer m_timer;
    updatecheck::Version m_current;
    updatecheck::Release m_release;
    updatecheck::InstallKind m_kind;
    QString m_state = "idle", m_message, m_skip, m_zipPath, m_unpacked, m_justUpdated;
    bool m_enabled = true, m_asked = false, m_autoCheck = false, m_manual = false, m_testing = false;
    double m_progress = 0;
    qint64 m_lastCheck = 0; // seconds since epoch
    std::unique_ptr<QFile> m_file;
    std::unique_ptr<QCryptographicHash> m_hash;
};

} // namespace mf
