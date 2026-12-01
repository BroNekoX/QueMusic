// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2025-2026 QueMusic Contributors
//
#include "ColorExtractor.h"

#include <QBuffer>
#include <QImageReader>
#include <QNetworkReply>
#include <QtConcurrent>

#include <algorithm>

namespace {

constexpr int kColorCount = 3;
constexpr int kSampleSize = 48; // 固定采样，控制遍历量
constexpr int kDecodeSize = 96; // 解码即降采样
constexpr int kSimilarDistance = 120;
constexpr int kSimilarDistanceSq = kSimilarDistance * kSimilarDistance;
constexpr qint64 kMaxCoverBytes = 8LL * 1024 * 1024;

// 封面无有效主色（纯灰/纯白）时的兜底配色
QVector<QColor> defaultColors()
{
    return { QColor(0x00, 0xEE, 0x66), QColor(0x00, 0xB1, 0xEE), QColor(0x9D, 0x4E, 0xDD) };
}

QImage readScaled(QImageReader &reader)
{
    const QSize size = reader.size();
    if (size.isValid() && (size.width() > kDecodeSize || size.height() > kDecodeSize))
        reader.setScaledSize(size.scaled(kDecodeSize, kDecodeSize, Qt::KeepAspectRatio));
    return reader.read();
}

QImage decodeForColor(const QString &path)
{
    QImageReader reader(path);
    reader.setAutoTransform(true);
    QImage image = readScaled(reader);
    if (image.isNull()) // 格式不支持缩放解码时退回整图
        image.load(path);
    return image;
}

QImage decodeForColor(const QByteArray &data)
{
    QBuffer buffer;
    buffer.setData(data);
    if (!buffer.open(QIODevice::ReadOnly))
        return QImage();
    QImageReader reader(&buffer);
    reader.setAutoTransform(true);
    QImage image = readScaled(reader);
    if (image.isNull())
        image.loadFromData(data);
    return image;
}

} // namespace

ColorExtractor::ColorExtractor(QObject *parent) : QObject(parent), m_networkManager(new QNetworkAccessManager(this))
{
    m_cache.setMaxCost(128);
    connect(m_networkManager, &QNetworkAccessManager::finished,
            this, &ColorExtractor::onImageDownloaded);
}

QUrl ColorExtractor::imageSource() const
{
    return m_imageSource;
}

void ColorExtractor::setImageSource(const QUrl &source)
{
    if (m_imageSource == source)
        return;
    m_imageSource = source;
    emit imageSourceChanged();
    extractColorsFromUrl(source);
}

QVector<QColor> ColorExtractor::dominantColors() const
{
    return m_dominantColors;
}

bool ColorExtractor::busy() const
{
    return m_busy;
}

void ColorExtractor::extractColorsFromUrl(const QUrl &url)
{
    m_imageSource = url;

    // 取消上一张封面的下载
    if (m_pendingReply) {
        m_pendingReply->abort();
        m_pendingReply.clear();
    }

    if (url.isLocalFile()) {
        const QString path = url.toLocalFile();
        runTask(url.toString(), [path]() {
            return extract(decodeForColor(path));
        });
    } else if (!url.isEmpty()) {
        QNetworkRequest request(url);
        request.setTransferTimeout(8000);
        request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                             QNetworkRequest::NoLessSafeRedirectPolicy);
        m_pendingReply = m_networkManager->get(request);
        QNetworkReply *reply = m_pendingReply;
        connect(reply, &QNetworkReply::downloadProgress, this, [reply](qint64 done, qint64) {
            if (done > kMaxCoverBytes)
                reply->abort();
        });
    }
}

void ColorExtractor::onImageDownloaded(QNetworkReply *reply)
{
    if (reply == m_pendingReply)
        m_pendingReply.clear();
    reply->deleteLater();

    if (reply->error() != QNetworkReply::NoError)
        return;

    const QByteArray data = reply->readAll();
    if (data.isEmpty() || data.size() > kMaxCoverBytes)
        return;
    const QString cacheKey = reply->url().toString();
    // 网络图解码也放后台
    runTask(cacheKey, [data]() {
        return extract(decodeForColor(data));
    });
}

void ColorExtractor::runTask(const QString &cacheKey, const std::function<ExtractionResult()> &task)
{
    if (cacheKey.isEmpty())
        return;

    if (ExtractionResult *cached = m_cache.object(cacheKey)) {
        applyResult(*cached);
        return;
    }

    ++m_generation;
    setBusy(true);

    // 只保留一个在跑的任务：快速切歌时旧任务的结果没人要，留着只是白占内存
    m_pendingKey = cacheKey;
    m_pendingTask = task;
    if (!m_taskRunning)
        startTask();
}

void ColorExtractor::startTask()
{
    if (m_pendingKey.isEmpty() || !m_pendingTask)
        return;

    const QString key = m_pendingKey;
    std::function<ExtractionResult()> task = std::move(m_pendingTask);
    m_pendingKey.clear();
    m_pendingTask = nullptr;

    m_taskRunning = true;
    const int generation = m_generation;
    auto *watcher = new QFutureWatcher<ExtractionResult>(this);
    connect(watcher, &QFutureWatcher<ExtractionResult>::finished, this,
            [this, watcher, generation, key]() {
                const ExtractionResult result = watcher->result();
                watcher->deleteLater();
                m_taskRunning = false;

                // 期间又切歌，丢弃过期结果
                if (generation == m_generation) {
                    if (!result.colors.isEmpty())
                        m_cache.insert(key, new ExtractionResult(result));
                    applyResult(result);
                    setBusy(false);
                }
                startTask();
            });
    watcher->setFuture(QtConcurrent::run(std::move(task)));
}

void ColorExtractor::applyResult(const ExtractionResult &result)
{
    m_dominantColors = result.colors;
    emit colorsExtracted(m_dominantColors);

    QStringList colorStrings;
    colorStrings.reserve(m_dominantColors.size());
    for (const QColor &color : m_dominantColors)
        colorStrings.append(color.name());
    emit colorsExtractedAsString(colorStrings);
}

void ColorExtractor::setBusy(bool busy)
{
    if (m_busy == busy)
        return;
    m_busy = busy;
    emit busyChanged();
}

// 工作线程：封面取色
ExtractionResult ColorExtractor::extract(const QImage &image)
{
    ExtractionResult result;
    if (image.isNull()) {
        result.colors = defaultColors();
        return result;
    }

    result.colors = computeDominantColors(image, kColorCount);
    return result;
}

QVector<QColor> ColorExtractor::computeDominantColors(const QImage &image, int count)
{
    if (image.isNull() || count <= 0)
        return defaultColors();

    // 先降采样再统计
    const QImage sampled = (image.width() > kSampleSize || image.height() > kSampleSize)
        ? image.scaled(kSampleSize, kSampleSize, Qt::KeepAspectRatio, Qt::FastTransformation)
        : image;
    const QImage rgb = sampled.format() == QImage::Format_RGB32 ? sampled : sampled.convertToFormat(QImage::Format_RGB32);

    struct Bucket
    {
        quint64 r = 0;
        quint64 g = 0;
        quint64 b = 0;
        quint32 n = 0;
    };

    // 量化打包成 15 位整型键，比拼接 QString 快一个数量级
    QHash<quint32, Bucket> buckets;
    buckets.reserve(512);

    for (int y = 0; y < rgb.height(); ++y) {
        const QRgb *line = reinterpret_cast<const QRgb *>(rgb.constScanLine(y));
        for (int x = 0; x < rgb.width(); ++x) {
            const QRgb pixel = line[x];
            const int r = qRed(pixel);
            const int g = qGreen(pixel);
            const int b = qBlue(pixel);

            if (r + g + b > 690) // 平均亮度 > 230，近白
                continue;

            const int maxVal = qMax(r, qMax(g, b));
            const int minVal = qMin(r, qMin(g, b));
            if (maxVal - minVal < 5) // 近灰色，对主题色无贡献
                continue;

            const quint32 key = (quint32(r >> 3) << 10) | (quint32(g >> 3) << 5)
                              | quint32(b >> 3);
            Bucket &bucket = buckets[key];
            bucket.r += r;
            bucket.g += g;
            bucket.b += b;
            ++bucket.n;
        }
    }

    if (buckets.isEmpty())
        return defaultColors();

    QVector<QPair<quint32, QColor>> ranked;
    ranked.reserve(buckets.size());
    for (auto it = buckets.constBegin(); it != buckets.constEnd(); ++it) {
        const Bucket &bucket = it.value();
        ranked.append({ bucket.n, QColor(int(bucket.r / bucket.n), int(bucket.g / bucket.n), int(bucket.b / bucket.n)) });
    }
    std::sort(ranked.begin(), ranked.end(),
              [](const QPair<quint32, QColor> &a, const QPair<quint32, QColor> &b) {
                  return a.first > b.first;
              });

    // 依次挑出互不相似的颜色并提亮
    QVector<QColor> result;
    result.reserve(count);
    for (const QPair<quint32, QColor> &entry : ranked) {
        if (result.size() >= count)
            break;

        const QColor &color = entry.second;
        bool similar = false;
        for (const QColor &selected : result) {
            const int dr = color.red() - selected.red();
            const int dg = color.green() - selected.green();
            const int db = color.blue() - selected.blue();
            if (dr * dr + dg * dg + db * db < kSimilarDistanceSq) { // 平方距离，省开方
                similar = true;
                break;
            }
        }
        if (similar)
            continue;

        const QColor hsv = color.toHsv();
        result.append(QColor::fromHsv(hsv.hue(), qMin(255, hsv.saturation() + 42), qBound(30, hsv.value() - 32, 200)));
    }

    return result.isEmpty() ? defaultColors() : result;
}
