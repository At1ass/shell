#pragma once

// Atomic file write — wraps QSaveFile so callers don't need to know the
// commit/cancel dance. QSaveFile internally writes to a sibling temp file
// and renames over the destination on commit; the destination either
// stays untouched on failure or contains the full new contents on success.

#include <QtCore/QString>
#include <QtCore/QByteArray>

#include <optional>
#include <vector>

namespace Atomic {

// Returns true on success. On failure, the original file at `path` is
// untouched and `*errorOut` (if non-null) holds a description.
bool writeFile(const QString& path,
               const QByteArray& bytes,
               QString* errorOut = nullptr);

struct FileChange {
    QString path;
    std::optional<QByteArray> before;
    std::optional<QByteArray> after;
};

// Stage all writes, check the preimages, and roll back committed changes
// if a later commit fails. An absent value represents an absent file.
bool applyChanges(const std::vector<FileChange>& changes, QString* errorOut);

} // namespace Atomic
