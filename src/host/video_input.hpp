#pragma once

#include "windows_file_path.hpp"
#include <QFile>
#include <fcntl.h>
#include <io.h>
#include <windows.h>
extern "C" {
#include <libavformat/avformat.h>
}

// Preview, thumbnails and frame inspection may all have readers open when
// Explorer moves the file to the Recycle Bin or the user renames it.
inline bool openSharedVideoFile(QFile &file, const QString &path) {
  const auto name = extendedWindowsFilePath(path);
  const auto handle = CreateFileW(reinterpret_cast<LPCWSTR>(name.utf16()), GENERIC_READ,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (handle == INVALID_HANDLE_VALUE) return false;
  const int fd = _open_osfhandle(reinterpret_cast<intptr_t>(handle), _O_RDONLY | _O_BINARY);
  if (fd < 0) {
    CloseHandle(handle);
    return false;
  }
  if (file.open(fd, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle)) return true;
  _close(fd);
  return false;
}

inline int openVideoDemuxer(AVFormatContext **context, const QString &path, AVDictionary **options) {
  QFile file;
  if (!openSharedVideoFile(file, path)) return AVERROR(EIO);
  const int result = av_dict_set_int(options, "fd", file.handle(), 0);
  if (result < 0) return result;
  // The seekable fd protocol duplicates the descriptor on open.
  return avformat_open_input(context, "fd:", nullptr, options);
}
