#pragma once

#include <QDir>
#include <QFileInfo>

inline QString extendedWindowsFilePath(const QString &path) {
  auto name = QDir::toNativeSeparators(QFileInfo(path).absoluteFilePath());
  if (!name.startsWith(QStringLiteral("\\\\?\\"))) {
    name = name.startsWith(QStringLiteral("\\\\"))
        ? QStringLiteral("\\\\?\\UNC\\") + name.mid(2) : QStringLiteral("\\\\?\\") + name;
  }
  return name;
}
