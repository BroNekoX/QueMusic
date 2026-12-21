// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "MediaTypes.h"

#include <QDir>
#include <QHash>
#include <utility>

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

// 仅供一次只读扫描复用。删除配套文件时继续检查磁盘上的实际同名文件。
class DirectoryIndex
{
public:
    bool hasOtherAudio(const QFileInfo &audio)
    {
        const QString path = audio.absolutePath();
        auto it = m_directories.constFind(path);
        if (it == m_directories.cend()) {
            QHash<QString, Candidate> names;
            for (const QFileInfo &file : audio.absoluteDir().entryInfoList(QDir::Files, QDir::NoSort)) {
                if (!MediaTypes::isAudioFile(file))
                    continue;
                const QString name = file.fileName();
                // 同时记录文件名，防止 Album.mp3.flac 误读 Album.mp3 的专用配套文件。
                record(names, file.completeBaseName(), name);
                record(names, name, name);
            }
            it = m_directories.insert(path, std::move(names));
        }
        const auto candidate = it->constFind(audio.completeBaseName().toCaseFolded());
        return candidate != it->cend()
            && (candidate->multiple || candidate->fileName != audio.fileName());
    }

    void clear() { m_directories.clear(); }

private:
    struct Candidate {
        QString fileName;
        bool multiple = false;
    };

    static void record(QHash<QString, Candidate> &names, const QString &key, const QString &fileName)
    {
        Candidate &candidate = names[key.toCaseFolded()];
        if (candidate.fileName.isEmpty())
            candidate.fileName = fileName;
        else if (candidate.fileName != fileName)
            candidate.multiple = true;
    }

    QHash<QString, QHash<QString, Candidate>> m_directories;
};

inline QString existingPath(const QFileInfo &audio, const QString &suffix,
                            DirectoryIndex *index = nullptr)
{
    const QString qualified = qualifiedPath(audio, suffix);
    if (QFileInfo(qualified).isFile())
        return qualified;
    const QString legacy = legacyPath(audio, suffix);
    if (QFileInfo(legacy).isFile()
        && !(index ? index->hasOtherAudio(audio) : hasOtherAudio(audio)))
        return legacy;
    return {};
}

} // namespace MediaSidecar
