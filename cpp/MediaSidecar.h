// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "MediaTypes.h"

#include <QDir>

namespace MediaSidecar {

inline QString qualifiedPath(const QFileInfo &audio, const QString &suffix)
{
    return audio.absoluteFilePath() + suffix;
}

inline QString legacyPath(const QFileInfo &audio, const QString &suffix)
{
    return audio.absoluteDir().filePath(audio.completeBaseName() + suffix);
}

inline bool hasOtherAudio(const QFileInfo &audio)
{
    const QString base = audio.completeBaseName();
    for (const QFileInfo &other : audio.absoluteDir().entryInfoList(QDir::Files)) {
        if (other.fileName() == audio.fileName() || !MediaTypes::isAudioFile(other))
            continue;
        // Album.mp3.json 既可能是 Album.mp3 的新配套文件，也可能是 Album.mp3.flac 的旧配套文件。
        if (other.completeBaseName().compare(base, Qt::CaseInsensitive) == 0
            || other.fileName().compare(base, Qt::CaseInsensitive) == 0)
            return true;
    }
    return false;
}

inline QString existingPath(const QFileInfo &audio, const QString &suffix)
{
    const QString qualified = qualifiedPath(audio, suffix);
    if (QFileInfo(qualified).isFile())
        return qualified;
    const QString legacy = legacyPath(audio, suffix);
    if (QFileInfo(legacy).isFile() && !hasOtherAudio(audio))
        return legacy;
    return {};
}

} // namespace MediaSidecar
