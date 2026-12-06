// Systems without a supported way to register system-wide shortcuts yet (Windows: RegisterHotKey is
// planned, with a key recorder in Settings, because Windows has no dialog for choosing them).
#include "platform/globalshortcuts.h"

#include <QObject>

namespace mf {

std::function<std::unique_ptr<IGlobalShortcuts>()> &IGlobalShortcuts::factoryOverride() {
    static std::function<std::unique_ptr<IGlobalShortcuts>()> f;
    return f;
}

namespace {
class NoShortcuts final : public IGlobalShortcuts {
public:
    void bind(const QVector<Shortcut> &) override {}
    bool available() const override { return false; }
    QString status() const override { return QObject::tr("System-wide shortcuts aren't available on Windows yet."); }
    QMap<QString, QString> triggers() const override { return {}; }
};
} // namespace

std::unique_ptr<IGlobalShortcuts> createGlobalShortcuts() {
    if (auto &f = IGlobalShortcuts::factoryOverride()) return f();
    return std::make_unique<NoShortcuts>();
}

} // namespace mf
