#pragma once
#include <QString>

struct VideoClipResult {
  QString error;
  double start = 0;
  double end = 0;
};

VideoClipResult writeVideoClip(const QString &source, const QString &path, double first, double last, bool precise);
