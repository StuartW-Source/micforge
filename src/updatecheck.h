// Update checks: versions, GitHub's release information, which download fits this system, and how this copy
// of MicForge was installed (which decides whether it can update itself). Pure functions, tested by
// tests/updatecheck_test.cpp; the network and installing are in updater.*.
#pragma once

#include <QByteArray>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QString>

namespace mf::updatecheck {

struct Version {
    int major = -1, minor = 0, patch = 0;
    bool valid() const { return major >= 0; }
    // "v0.3.2", "0.3.2" -> 0.3.2; pre-releases ("0.4.0-rc1") are not offered as updates.
    static Version parse(const QString &text) {
        static const QRegularExpression re(QStringLiteral("^v?(\\d+)\\.(\\d+)(?:\\.(\\d+))?$"));
        const auto m = re.match(text.trimmed());
        if (!m.hasMatch()) return {};
        return {m.captured(1).toInt(), m.captured(2).toInt(), m.captured(3).isEmpty() ? 0 : m.captured(3).toInt()};
    }
    bool operator<(const Version &o) const {
        if (major != o.major) return major < o.major;
        if (minor != o.minor) return minor < o.minor;
        return patch < o.patch;
    }
    bool operator==(const Version &o) const { return major == o.major && minor == o.minor && patch == o.patch; }
    QString toString() const { return QStringLiteral("%1.%2.%3").arg(major).arg(minor).arg(patch); }
};

struct Release {
    bool valid = false;
    Version version;
    QString notes;      // Markdown
    QString pageUrl;    // the release page on GitHub
    QString assetName, assetUrl, sha256; // the download for this system ("" = none)
    qint64 assetSize = 0;
};

// GitHub's "latest release" JSON. `platformSuffix` picks the download, e.g. "windows-x64.zip" (Linux: "").
// `allowHttp` is only for tests against a local server (MICFORGE_UPDATE_URL + MICFORGE_UPDATE_ALLOW_HTTP).
inline Release parseRelease(const QByteArray &json, const QString &platformSuffix, bool allowHttp = false) {
    Release r;
    const QJsonObject o = QJsonDocument::fromJson(json).object();
    if (o.isEmpty() || o.value("draft").toBool() || o.value("prerelease").toBool()) return r;
    r.version = Version::parse(o.value("tag_name").toString());
    if (!r.version.valid()) return r;
    r.notes = o.value("body").toString();
    r.pageUrl = o.value("html_url").toString();
    if (!r.pageUrl.startsWith("https://")) r.pageUrl.clear();
    r.valid = true;
    if (platformSuffix.isEmpty()) return r;
    const QString wanted = QStringLiteral("MicForge-%1-%2").arg(r.version.toString(), platformSuffix);
    for (const QJsonValue &v : o.value("assets").toArray()) {
        const QJsonObject a = v.toObject();
        if (a.value("name").toString() != wanted) continue;
        const QString url = a.value("browser_download_url").toString();
        if (!url.startsWith("https://") && !(allowHttp && url.startsWith("http://"))) continue; // never plain http
        r.assetName = wanted;
        r.assetUrl = url;
        r.assetSize = qint64(a.value("size").toDouble());
        const QString digest = a.value("digest").toString(); // "sha256:<hex>" (GitHub computes it)
        if (digest.startsWith("sha256:")) r.sha256 = digest.mid(7).toLower();
    }
    return r;
}

enum class InstallKind {
    WindowsPortable,  // unzipped folder MicForge can write to: updates itself
    WindowsReadOnly,  // e.g. under Program Files without write access: download page only
    LinuxPackage,     // /usr (AUR/pacman): the package manager updates it
    LinuxLocal,       // ~/.local (install.sh): re-run the installer from new source
    Development,      // a build folder
};

// `appDir` is the folder of the running program; `writable` whether MicForge can replace it.
inline InstallKind installKind(const QString &appDir, bool windows, bool writable, const QString &home) {
    if (windows) return writable ? InstallKind::WindowsPortable : InstallKind::WindowsReadOnly;
    if (appDir.startsWith("/usr/")) return InstallKind::LinuxPackage;
    if (!home.isEmpty() && appDir.startsWith(home + "/.local/")) return InstallKind::LinuxLocal;
    return InstallKind::Development;
}

} // namespace mf::updatecheck
