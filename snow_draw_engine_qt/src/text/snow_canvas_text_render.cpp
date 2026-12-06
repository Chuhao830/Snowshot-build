#include "snow_canvas_text_render.h"

#include "snow_canvas_fill_render.h"
#include "snow_canvas_text.h"
#include "snow_canvas_text_layout.h"

#include <QAbstractTextDocumentLayout>
#include <QBrush>
#include <QColor>
#include <QGuiApplication>
#include <QImage>
#include <QHashFunctions>
#include <QPainter>
#include <QPainterPath>
#include <QPen>
#include <QPixmap>
#include <QTextBlock>
#include <QTextCharFormat>
#include <QTextCursor>
#include <QTextDocument>
#include <QTextLayout>
#include <QTextLine>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace snow_canvas_text_render {
namespace {

namespace text_layout = snow_canvas_text_layout;

enum class RenderPhase { Background, Contents, Shadow, Stroke, Geometry };

struct LayoutKey {
    QString text;
    QFont font;
    double scale = 1.0;
    double zoom = 1.0;
    double width = 1.0;
    double height = 1.0;
    SnowTextHorizontalAlign horizontalAlignment = SNOW_TEXT_HORIZONTAL_ALIGN_LEFT;
    SnowTextVerticalAlign verticalAlignment = SNOW_TEXT_VERTICAL_ALIGN_TOP;
    RenderPhase phase = RenderPhase::Geometry;
    QRgb color = 0;
    double strokeWidth = 0.0;
    qreal devicePixelRatio = 1.0;
    int logicalDpiX = 0;
    int logicalDpiY = 0;

    bool operator==(const LayoutKey& other) const {
        return text == other.text && font == other.font && scale == other.scale &&
               zoom == other.zoom && width == other.width && height == other.height &&
               horizontalAlignment == other.horizontalAlignment &&
               verticalAlignment == other.verticalAlignment && phase == other.phase &&
               color == other.color && strokeWidth == other.strokeWidth &&
               devicePixelRatio == other.devicePixelRatio && logicalDpiX == other.logicalDpiX &&
               logicalDpiY == other.logicalDpiY;
    }
};

struct LayoutKeyHash {
    std::size_t operator()(const LayoutKey& key) const {
        return qHashMulti(0, key.text, key.font, key.scale, key.zoom, key.width, key.height,
                          static_cast<int>(key.horizontalAlignment),
                          static_cast<int>(key.verticalAlignment), static_cast<int>(key.phase),
                          key.color, key.strokeWidth, key.devicePixelRatio, key.logicalDpiX,
                          key.logicalDpiY);
    }
};

struct RetainedLayout {
    LayoutKey key;
    std::shared_ptr<const text_layout::DocumentLayout> layout;
    std::size_t characters = 0;
    std::size_t estimatedBytes = 0;
};

struct RenderCache {
    std::list<RetainedLayout> layouts;
    std::unordered_map<LayoutKey, std::list<RetainedLayout>::iterator, LayoutKeyHash> entries;
    RenderCacheDiagnostics diagnostics;
    std::uint64_t fontDatabaseRevision = 0;
};

std::atomic<std::uint64_t> g_fontDatabaseRevision{1};

RenderCache& renderCache() {
    // Each QTextDocument is created, painted, and destroyed on its rendering thread.
    thread_local RenderCache cache;
    return cache;
}

void synchronizeFontDatabase(RenderCache& cache) {
    static std::once_flag connectionOnce;
    if (qGuiApp != nullptr) {
        std::call_once(connectionOnce, [] {
            QObject::connect(
                qGuiApp, &QGuiApplication::fontDatabaseChanged, qGuiApp,
                [] { g_fontDatabaseRevision.fetch_add(1, std::memory_order_relaxed); },
                Qt::DirectConnection);
        });
    }
    const auto revision = g_fontDatabaseRevision.load(std::memory_order_relaxed);
    if (cache.fontDatabaseRevision != revision) {
        cache.entries.clear();
        cache.layouts.clear();
        cache.diagnostics = {};
        cache.fontDatabaseRevision = revision;
    }
}

QColor toQColor(const SnowColorRgba8& color) {
    return QColor(color.r, color.g, color.b, color.a);
}

// 反差阴影颜色：由描边色压暗推导，保证在浅色背景上仍然形成清晰的对比轮廓。
QColor contrastShadowColor(const SnowColorRgba8& stroke) {
    const QColor base = toQColor(stroke);
    constexpr double kDarken = 0.45;
    QColor shadow(static_cast<int>(base.red() * kDarken),
                  static_cast<int>(base.green() * kDarken),
                  static_cast<int>(base.blue() * kDarken));
    shadow.setAlpha(qMin(255, static_cast<int>(base.alpha() * 0.7)));
    return shadow;
}

namespace {

void boxBlurAlphaPass(std::vector<uint8_t>& pixels, int width, int height, int radius,
                      bool horizontal) {
    if (radius <= 0 || width <= 0 || height <= 0) {
        return;
    }
    std::vector<uint8_t> output(pixels.size(), 0);
    const int span = radius * 2 + 1;
    if (horizontal) {
        for (int y = 0; y < height; ++y) {
            const uint8_t* row = pixels.data() + static_cast<std::size_t>(y) * width;
            uint8_t* out = output.data() + static_cast<std::size_t>(y) * width;
            int sum = 0;
            for (int x = -radius; x <= radius; ++x) {
                if (x >= 0 && x < width) {
                    sum += row[x];
                }
            }
            for (int x = 0; x < width; ++x) {
                out[x] = static_cast<uint8_t>(sum / span);
                const int add = x + radius + 1;
                const int drop = x - radius;
                if (add < width) {
                    sum += row[add];
                }
                if (drop >= 0) {
                    sum -= row[drop];
                }
            }
        }
    } else {
        for (int x = 0; x < width; ++x) {
            int sum = 0;
            for (int y = -radius; y <= radius; ++y) {
                if (y >= 0 && y < height) {
                    sum += pixels[static_cast<std::size_t>(y) * width + x];
                }
            }
            for (int y = 0; y < height; ++y) {
                output[static_cast<std::size_t>(y) * width + x] =
                    static_cast<uint8_t>(sum / span);
                const int add = y + radius + 1;
                const int drop = y - radius;
                if (add < height) {
                    sum += pixels[static_cast<std::size_t>(add) * width + x];
                }
                if (drop >= 0) {
                    sum -= pixels[static_cast<std::size_t>(drop) * width + x];
                }
            }
        }
    }
    pixels.swap(output);
}

// 两次分离式箱式模糊近似高斯，仅处理 alpha 通道。
std::vector<uint8_t> blurredAlphaChannel(const QImage& image, int radius) {
    std::vector<uint8_t> alpha(static_cast<std::size_t>(image.width()) * image.height(), 0);
    for (int y = 0; y < image.height(); ++y) {
        const QRgb* line = reinterpret_cast<const QRgb*>(image.constScanLine(y));
        uint8_t* out = alpha.data() + static_cast<std::size_t>(y) * image.width();
        for (int x = 0; x < image.width(); ++x) {
            out[x] = static_cast<uint8_t>(qAlpha(line[x]));
        }
    }
    if (radius > 0) {
        for (int pass = 0; pass < 2; ++pass) {
            boxBlurAlphaPass(alpha, image.width(), image.height(), radius, true);
            boxBlurAlphaPass(alpha, image.width(), image.height(), radius, false);
        }
    }
    return alpha;
}

} // namespace

std::shared_ptr<const text_layout::DocumentLayout>
preparedLayout(QPainter& painter, const SnowSceneDisplayItem& item, const QFont& baseFont,
               double zoom, const QString& text, RenderPhase phase, double penWidth = 0.0) {
    const double safeZoom = qMax(0.0001, zoom);
    const auto resolution = text_layout::resolveFont(baseFont, item, 1.0);
    LayoutKey key;
    key.text = text;
    key.font = resolution.font;
    key.scale = resolution.scale;
    key.zoom = safeZoom;
    key.width = qMax(1.0, item.width);
    key.height = qMax(1.0, item.height);
    key.horizontalAlignment = item.text_horizontal_align;
    key.verticalAlignment = item.text_vertical_align;
    key.phase = phase;
    if (phase == RenderPhase::Stroke) {
        key.color = toQColor(item.stroke).rgba();
        key.strokeWidth = item.stroke_width / resolution.scale;
    } else if (phase == RenderPhase::Shadow) {
        // 蒙版按不透明绘制，最终合成时再乘以阴影透明度，避免 alpha 被衰减两次。
        QColor shadow = contrastShadowColor(item.stroke);
        shadow.setAlpha(255);
        key.color = shadow.rgba();
        key.strokeWidth = penWidth / resolution.scale;
    }
    if (painter.device() != nullptr) {
        key.devicePixelRatio = painter.device()->devicePixelRatioF();
        key.logicalDpiX = painter.device()->logicalDpiX();
        key.logicalDpiY = painter.device()->logicalDpiY();
    }

    auto& cache = renderCache();
    synchronizeFontDatabase(cache);
    const auto found = cache.entries.find(key);
    if (found != cache.entries.end()) {
        ++cache.diagnostics.hits;
        cache.layouts.splice(cache.layouts.begin(), cache.layouts, found->second);
        return found->second->layout;
    }

    auto layout = std::make_shared<text_layout::DocumentLayout>(text_layout::createDocumentLayout(
        item, baseFont, safeZoom, text, phase == RenderPhase::Background));
    ++cache.diagnostics.builds;
    QTextDocument& document = layout->textDocument();
    document.setUndoRedoEnabled(false);
    if (phase == RenderPhase::Stroke || phase == RenderPhase::Shadow) {
        QTextCursor cursor(&document);
        cursor.select(QTextCursor::Document);
        QTextCharFormat format;
        QPen outlinePen(QColor::fromRgba(key.color), key.strokeWidth, Qt::SolidLine, Qt::RoundCap,
                        Qt::RoundJoin);
        outlinePen.setMiterLimit(2.0);
        format.setTextOutline(outlinePen);
        format.setForeground(QBrush(Qt::transparent));
        cursor.mergeCharFormat(format);
    }
    const auto characters = static_cast<std::size_t>(document.characterCount());
    // Conservatively account for the document, blocks, glyph runs, key, and cache nodes.
    const auto estimatedBytes = 4096u + sizeof(RetainedLayout) + sizeof(LayoutKey) +
                                static_cast<std::size_t>(text.size()) * (64u + sizeof(QChar)) +
                                static_cast<std::size_t>(key.font.key().size()) * sizeof(QChar) +
                                static_cast<std::size_t>(document.blockCount()) * 256u;
    if (characters > kRenderCacheCharacterLimit || estimatedBytes > kRenderCacheByteLimit) {
        return layout;
    }
    while (cache.layouts.size() >= kRenderCacheEntryLimit ||
           cache.diagnostics.retainedCharacters + characters > kRenderCacheCharacterLimit ||
           cache.diagnostics.estimatedBytes + estimatedBytes > kRenderCacheByteLimit) {
        const auto& oldest = cache.layouts.back();
        cache.diagnostics.retainedCharacters -= oldest.characters;
        cache.diagnostics.estimatedBytes -= oldest.estimatedBytes;
        cache.entries.erase(oldest.key);
        cache.layouts.pop_back();
        ++cache.diagnostics.evictions;
    }
    cache.layouts.push_front({std::move(key), layout, characters, estimatedBytes});
    try {
        cache.entries.emplace(cache.layouts.front().key, cache.layouts.begin());
    } catch (...) {
        cache.layouts.pop_front();
        throw;
    }
    cache.diagnostics.retainedCharacters += characters;
    cache.diagnostics.estimatedBytes += estimatedBytes;
    cache.diagnostics.entries = cache.layouts.size();
    return layout;
}

} // namespace

RenderCacheDiagnostics renderCacheDiagnosticsForCurrentThread() {
    auto& cache = renderCache();
    synchronizeFontDatabase(cache);
    return cache.diagnostics;
}

void clearRenderCacheForCurrentThread() {
    auto& cache = renderCache();
    cache.entries.clear();
    cache.layouts.clear();
    cache.diagnostics = {};
    cache.fontDatabaseRevision = g_fontDatabaseRevision.load(std::memory_order_relaxed);
}

void resetLayoutCacheForCurrentThread() {
    clearRenderCacheForCurrentThread();
}

LayoutCacheStats layoutCacheStatsForCurrentThread() {
    const auto diagnostics = renderCacheDiagnosticsForCurrentThread();
    return {static_cast<qsizetype>(diagnostics.entries),
            static_cast<qsizetype>(diagnostics.estimatedBytes), diagnostics.builds};
}

void drawContents(QPainter& painter, const SnowSceneDisplayItem& item, const QFont& baseFont,
                  const QRectF& localRect, double zoom) {
    if (item.text_color.a == 0 || item.font_size <= 0.0) {
        return;
    }
    const QString text = snow_canvas_text::textFromSceneItem(item);
    if (text.isEmpty()) {
        return;
    }

    const auto layout = preparedLayout(painter, item, baseFont, zoom, text, RenderPhase::Contents);

    painter.save();
    painter.translate(localRect.left(), localRect.top() + layout->topOffset);
    painter.scale(layout->documentToViewScale(), layout->documentToViewScale());
    // Foreground is paint state, so color changes can reuse the immutable layout.
    text_layout::drawDocument(painter, *layout, toQColor(item.text_color));
    painter.restore();
}

void drawBackground(QPainter& painter, const SnowSceneDisplayItem& item, const QFont& baseFont,
                    const QRectF& localRect, double zoom) {
    if (!snow_canvas_fill_render::hasVisibleFill(item.fill, item.fill_style) ||
        item.font_size <= 0.0) {
        return;
    }

    const QString text = snow_canvas_text::textFromSceneItem(item);
    const auto layout =
        preparedLayout(painter, item, baseFont, zoom, text, RenderPhase::Background);
    const QTextDocument& document = layout->textDocument();
    // The pill padding comes from the engine's published fill-padding
    // contract. Never measure padding here: a font-metrics line height would
    // drift from the contract edge the dirty regions are derived from.
    const SnowTextPaintOutset fillOutset = snow_scene_text_fill_outset(&item);
    const double canvasToDocument = 1.0 / layout->documentToCanvasScale;
    const double horizontalPadding = fillOutset.x * canvasToDocument;
    const double verticalPadding = fillOutset.y * canvasToDocument;
    const double radius =
        qMax(qMax(item.corner_radii.top_left, item.corner_radii.top_right),
             qMax(item.corner_radii.bottom_right, item.corner_radii.bottom_left)) *
        canvasToDocument;

    painter.save();
    painter.translate(localRect.left(), localRect.top() + layout->topOffset);
    painter.scale(layout->documentToViewScale(), layout->documentToViewScale());
    painter.setPen(Qt::NoPen);

    const double fillCoordinateScale = canvasToDocument;
    for (QTextBlock block = document.begin(); block.isValid(); block = block.next()) {
        QTextLayout* blockLayout = block.layout();
        if (blockLayout == nullptr) {
            continue;
        }
        const QRectF blockRect = document.documentLayout()->blockBoundingRect(block);
        for (int index = 0; index < blockLayout->lineCount(); ++index) {
            const QTextLine line = blockLayout->lineAt(index);
            if (!line.isValid()) {
                continue;
            }
            // x() is the layout box origin; naturalTextRect() also includes
            // Qt's horizontal alignment offset within that box.
            QRectF lineRect = line.naturalTextRect().translated(blockRect.topLeft());
            lineRect.setWidth(qMax(1.0, lineRect.width()));
            // Match the vertical extent allocated by QTextDocument. The glyph box's
            // fractional height can end short of the measured bounds when scaled up.
            const double lineBottom = index + 1 < blockLayout->lineCount()
                                          ? blockRect.top() + blockLayout->lineAt(index + 1).y()
                                          : blockRect.bottom();
            lineRect.setBottom(qMax(lineRect.top() + 1.0, lineBottom));
            lineRect.adjust(-horizontalPadding, -verticalPadding, horizontalPadding,
                            verticalPadding);
            const double clampedRadius =
                qMin(radius, qMin(lineRect.width(), lineRect.height()) / 2.0);
            QPainterPath backgroundPath;
            if (clampedRadius > 0.0) {
                backgroundPath.addRoundedRect(lineRect, clampedRadius, clampedRadius);
            } else {
                backgroundPath.addRect(lineRect);
            }
            snow_canvas_fill_render::drawTextBackgroundFill(painter, backgroundPath, item.fill,
                                                            item.fill_style, item.font_size,
                                                            fillCoordinateScale);
        }
    }

    painter.restore();
}

void drawStroke(QPainter& painter, const SnowSceneDisplayItem& item, const QFont& baseFont,
                const QRectF& localRect, double zoom) {
    const double strokeWidth = item.stroke_width * zoom;
    if (item.stroke.a == 0 || strokeWidth <= 0.0 || item.font_size <= 0.0) {
        return;
    }
    const QString text = snow_canvas_text::textFromSceneItem(item);
    if (text.isEmpty()) {
        return;
    }

    const auto layout = preparedLayout(painter, item, baseFont, zoom, text, RenderPhase::Stroke);

    painter.save();
    painter.translate(localRect.left(), localRect.top() + layout->topOffset);
    painter.scale(layout->documentToViewScale(), layout->documentToViewScale());
    text_layout::drawDocument(painter, *layout);
    painter.restore();
}

void drawContrastShadow(QPainter& painter, const SnowSceneDisplayItem& item, const QFont& baseFont,
                        const QRectF& localRect, double zoom) {
    const double strokeWidth = item.stroke_width * zoom;
    if (item.stroke.a == 0 || strokeWidth <= 0.0 || item.font_size <= 0.0) {
        return;
    }
    // Snipaste 行为：文字颜色半透明时禁用描边阴影。
    if (item.stroke.a < 250) {
        return;
    }
    const QString text = snow_canvas_text::textFromSceneItem(item);
    if (text.isEmpty()) {
        return;
    }

    // Snipaste 式处理：描边外侧只轻微外扩，再接一层高斯近似模糊，形成柔和渐变而非第二道硬边。
    const double spread = qBound(0.8, strokeWidth * 0.45, 3.2);
    const double blurRadius = qBound(1.0, spread * 0.9, 3.0);
    const double penWidth = strokeWidth + 2.0 * spread;
    const auto layout =
        preparedLayout(painter, item, baseFont, zoom, text, RenderPhase::Shadow, penWidth);

    const double scale = layout->documentToViewScale();
    const QSizeF documentSize = layout->textDocument().size();
    const double textWidth = qMax(1.0, documentSize.width() * scale);
    const double textHeight = qMax(1.0, documentSize.height() * scale);
    const double docTop = layout->topOffset;
    const double margin = blurRadius * 2.0 + 2.0;

    const double imageTop = qMin(0.0, docTop) - margin;
    const double imageHeight =
        qMax(textHeight, docTop + textHeight) - qMin(0.0, docTop) + margin * 2.0;
    const int pixelWidth = qCeil(textWidth + margin * 2.0);
    const int pixelHeight = qCeil(imageHeight);
    // 极端大文本框直接跳过阴影，避免拖慢画布重绘。
    if (pixelWidth <= 0 || pixelHeight <= 0 ||
        static_cast<qint64>(pixelWidth) * pixelHeight > 4000000) {
        return;
    }

    QImage mask(pixelWidth, pixelHeight, QImage::Format_ARGB32);
    mask.fill(Qt::transparent);
    {
        QPainter maskPainter(&mask);
        maskPainter.setRenderHint(QPainter::Antialiasing, true);
        maskPainter.setRenderHint(QPainter::TextAntialiasing, true);
        maskPainter.translate(margin, margin + (docTop - qMin(0.0, docTop)));
        maskPainter.scale(scale, scale);
        text_layout::drawDocument(maskPainter, *layout);
    }

    const auto alpha = blurredAlphaChannel(mask, qRound(blurRadius));
    const QColor shadowColor = contrastShadowColor(item.stroke);
    const int colorAlpha = shadowColor.alpha();
    QImage shadow(pixelWidth, pixelHeight, QImage::Format_ARGB32);
    for (int y = 0; y < pixelHeight; ++y) {
        QRgb* line = reinterpret_cast<QRgb*>(shadow.scanLine(y));
        const uint8_t* maskLine = alpha.data() + static_cast<std::size_t>(y) * pixelWidth;
        for (int x = 0; x < pixelWidth; ++x) {
            const int a = static_cast<int>(maskLine[x]) * colorAlpha / 255;
            line[x] = qRgba(shadowColor.red(), shadowColor.green(), shadowColor.blue(), a);
        }
    }

    painter.save();
    painter.setRenderHint(QPainter::SmoothPixmapTransform, true);
    // Snipaste 的阴影略微下垂，不是四面等宽的光晕。
    painter.translate(localRect.left() - margin, localRect.top() + imageTop + 1.0);
    painter.drawImage(QPointF(0.0, 0.0), shadow);
    painter.restore();
}

void drawHoverUnderlines(QPainter& painter, const SnowSceneDisplayItem& item, const QFont& baseFont,
                         const QRectF& localRect, double zoom, const QColor& color,
                         double strokeWidth) {
    const QString text = snow_canvas_text::textFromSceneItem(item);
    if (text.isEmpty() || !color.isValid() || color.alpha() == 0 || strokeWidth <= 0.0 ||
        item.font_size <= 0.0) {
        return;
    }

    const auto layout = preparedLayout(painter, item, baseFont, zoom, text, RenderPhase::Geometry);
    const QTextDocument& document = layout->textDocument();

    painter.save();
    painter.translate(localRect.left(), localRect.top() + layout->topOffset);
    painter.scale(layout->documentToViewScale(), layout->documentToViewScale());
    painter.setPen(QPen(color, strokeWidth / layout->documentToViewScale(), Qt::SolidLine,
                        Qt::RoundCap, Qt::RoundJoin));
    painter.setBrush(Qt::NoBrush);

    for (QTextBlock block = document.begin(); block.isValid(); block = block.next()) {
        QTextLayout* blockLayout = block.layout();
        if (blockLayout == nullptr) {
            continue;
        }
        const QRectF blockRect = document.documentLayout()->blockBoundingRect(block);
        for (int index = 0; index < blockLayout->lineCount(); ++index) {
            const QTextLine line = blockLayout->lineAt(index);
            if (!line.isValid()) {
                continue;
            }
            const QRectF lineRect = line.naturalTextRect().translated(blockRect.topLeft());
            if (lineRect.width() <= 0.0) {
                continue;
            }
            painter.drawLine(lineRect.bottomLeft(), lineRect.bottomRight());
        }
    }
    painter.restore();
}

} // namespace snow_canvas_text_render
