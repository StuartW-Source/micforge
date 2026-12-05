// Windows implementation of IAutostart: a value under HKCU\Software\Microsoft\Windows\CurrentVersion\Run
// (per user, no administrator rights). The test instance (MICFORGE_TEST) uses its own key instead.
#include "platform/autostart.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QSettings>

namespace mf {
namespace {

class WindowsAutostart final : public IAutostart {
public:
    bool enabled() const override { return settings().contains(valueName()); }

    void setEnabled(bool on, bool hidden) override {
        QSettings s = settings();
        if (on) s.setValue(valueName(), command(hidden));
        else s.remove(valueName());
    }

    // Keep the entry pointing at this copy when it's an installed one, or when the old target is gone.
    void refresh(bool hidden) override {
        if (!enabled()) return;
        const QString current = settings().value(valueName()).toString().section('"', 1, 1);
        const QString self = QDir::toNativeSeparators(QCoreApplication::applicationFilePath());
        if (current.compare(self, Qt::CaseInsensitive) == 0) return;
        const bool installed = self.contains("\\Program Files", Qt::CaseInsensitive)
                            || self.contains("\\AppData\\Local\\Programs\\", Qt::CaseInsensitive);
        if (installed || !QFileInfo::exists(current)) {
            qInfo("autostart: login entry now points at %s (was %s)", qPrintable(self), qPrintable(current));
            setEnabled(true, hidden);
        }
    }

    QString describe() const override { return settings().fileName() + "\\" + valueName(); }

private:
    static QSettings settings() {
        if (qEnvironmentVariableIsSet("MICFORGE_TEST"))
            return QSettings("HKEY_CURRENT_USER\\Software\\MicForgeTest\\Run", QSettings::NativeFormat);
        return QSettings("HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\CurrentVersion\\Run", QSettings::NativeFormat);
    }
    static QString valueName() { return QStringLiteral("MicForge"); }
    static QString command(bool hidden) {
        return "\"" + QDir::toNativeSeparators(QCoreApplication::applicationFilePath()) + "\"" + (hidden ? " --minimized" : "");
    }
};

} // namespace

std::unique_ptr<IAutostart> createAutostart() { return std::make_unique<WindowsAutostart>(); }

} // namespace mf
