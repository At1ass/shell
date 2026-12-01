#include "Atomic.h"

#include <QtCore/QSaveFile>
#include <QtCore/QFileInfo>
#include <QtCore/QDir>
#include <QtCore/QTemporaryDir>
#include <memory>

namespace Atomic {

bool writeFile(const QString& path, const QByteArray& bytes, QString* errorOut) {
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        if (errorOut) *errorOut = QStringLiteral("Cannot open for write: ") + path
                                + QStringLiteral(" (") + f.errorString() + QLatin1Char(')');
        return false;
    }
    const qint64 written = f.write(bytes);
    if (written != bytes.size()) {
        if (errorOut) *errorOut = QStringLiteral("Short write to ") + path;
        f.cancelWriting();
        return false;
    }
    if (!f.commit()) {
        if (errorOut) *errorOut = QStringLiteral("Commit failed: ") + path
                                + QStringLiteral(" (") + f.errorString() + QLatin1Char(')');
        return false;
    }
    return true;
}

namespace {

bool matches(const QString& path, const std::optional<QByteArray>& expected) {
    if (!expected) return !QFileInfo::exists(path) && !QFileInfo(path).isSymLink();
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return false;
    const auto bytes = file.readAll();
    return file.error() == QFileDevice::NoError && bytes == *expected;
}

} // namespace

bool applyChanges(const std::vector<FileChange>& changes, QString* errorOut) {
    std::vector<std::unique_ptr<QSaveFile>> staged;
    staged.reserve(changes.size());
    for (const auto& change : changes) {
        if (!matches(change.path, change.before)) {
            if (errorOut) *errorOut = QStringLiteral("Calendar file changed on disk: ") + change.path;
            return false;
        }
        auto file = change.after ? std::make_unique<QSaveFile>(change.path) : nullptr;
        if (file && (!file->open(QIODevice::WriteOnly) || file->write(*change.after) != change.after->size())) {
            if (errorOut) *errorOut = QStringLiteral("Cannot stage calendar update: ") + change.path
                                    + QStringLiteral(" (") + file->errorString() + QLatin1Char(')');
            return false;
        }
        staged.push_back(std::move(file));
    }

    size_t committed = 0;
    for (; committed < changes.size(); ++committed) {
        const auto& change = changes[committed];
        if (!matches(change.path, change.before)
                || !(staged[committed] ? staged[committed]->commit() : QFile::remove(change.path)))
            break;
    }
    if (committed == changes.size()) return true;

    QString message = QStringLiteral("Could not commit calendar update: ") + changes[committed].path;
    std::unique_ptr<QTemporaryDir> recovery;
    while (committed > 0) {
        const auto& change = changes[--committed];
        const bool restored = matches(change.path, change.after)
            && (change.before ? writeFile(change.path, *change.before) : QFile::remove(change.path));
        if (restored) continue;
        message += QStringLiteral("; could not restore ") + change.path;
        if (!change.before) continue;
        if (!recovery) recovery = std::make_unique<QTemporaryDir>(QDir::tempPath() + "/shell-calendar-recovery-XXXXXX");
        if (recovery->isValid()) {
            const QString backup = recovery->filePath(QString::number(committed) + ".ics");
            if (writeFile(backup, *change.before)) {
                recovery->setAutoRemove(false);
                message += QStringLiteral(" (original saved at ") + backup + QLatin1Char(')');
            }
        }
    }
    if (errorOut) *errorOut = message;
    return false;
}

} // namespace Atomic
