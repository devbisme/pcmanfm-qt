/*
    This program is free software; you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation; either version 2 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License along
    with this program; if not, write to the Free Software Foundation, Inc.,
    51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
*/

#include "ebookreader.h"

#include <QBuffer>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QImageReader>
#include <QRegularExpression>
#include <QSet>
#include <QStringDecoder>
#include <QUrl>
#include <QXmlStreamReader>
#include <functional>
#include <map>
#include <memory>
#include <vector>

#ifdef HAVE_LIBARCHIVE
#include <archive.h>
#include <archive_entry.h>
#endif
#ifdef HAVE_LIBMOBI
#include <mobi.h>
#endif

namespace PCManFM {

namespace {

constexpr int kMaxBookImages = 100;
constexpr int kMaxCssChars = 256 * 1024;
[[maybe_unused]] constexpr qint64 kMaxEntryBytes = 32 * 1024 * 1024; // one file inside an EPUB

QString trEbook(const char* text) {
    return QCoreApplication::translate("PCManFM::EbookReader", text);
}

QString decodeHtml(const QByteArray& data) {
    // Honours a BOM or a declared charset; otherwise UTF-8.
    QStringDecoder decoder = QStringDecoder::decoderForHtml(data);
    return decoder.isValid() ? decoder.decode(data) : QString::fromUtf8(data);
}

// Shrunk to fit the box, never enlarged.
[[maybe_unused]] QImage decodeImage(const QByteArray& data, const QSize& box, qreal dpr) {
    QBuffer buffer;
    buffer.setData(data);
    buffer.open(QIODevice::ReadOnly);
    QImageReader reader(&buffer);
    reader.setAutoTransform(true);
    const QSize natural = reader.size();
    if(natural.isValid() && (natural.width() > box.width() || natural.height() > box.height())) {
        reader.setScaledSize(natural.scaled(box, Qt::KeepAspectRatio).expandedTo(QSize(1, 1)));
    }
    QImage image = reader.read();
    if(!image.isNull()) {
        image.setDevicePixelRatio(dpr);
    }
    return image;
}

// Some books have a placeholder of a pixel or so for a cover.
[[maybe_unused]] QImage realCover(const QImage& cover) {
    const QSizeF size = cover.deviceIndependentSize();
    return size.width() < 16 || size.height() < 16 ? QImage() : cover;
}

bool hasScheme(const QString& link) {
    static const QRegularExpression scheme(QStringLiteral("^[A-Za-z][A-Za-z0-9+.-]*:"));
    return scheme.match(link).hasMatch();
}

bool hasVisibleText(const QString& html) {
    static const QRegularExpression markup(QStringLiteral("<[^>]*>|&nbsp;|&#160;|&#xa0;|\\s"),
                                           QRegularExpression::CaseInsensitiveOption);
    QString text = html;
    text.remove(markup);
    return !text.isEmpty();
}

struct Chapter {
    QString key;  // its path inside the book, for resolving relative links
    QString html; // the whole file
};

// Turns links in the chapters into ones that work in the single document
// they're joined into. Both return an empty string to leave a link alone.
using ImageResolver = std::function<QString(int chapter, const QString& src)>;
using ChapterResolver = std::function<int(int chapter, const QString& path)>;

QString chapterAnchor(int chapter) {
    return QStringLiteral("ebook-chapter-%1").arg(chapter);
}

const QString kCoverId = QStringLiteral("ebook-res:cover");

// Joins the chapters' bodies in order, up to about maxChars. Images get only
// their (resolved) source, so a width set in the book can't make the view
// scroll sideways; ones that can't be resolved are left out. If the cover is
// shown above the text (skipCover), image-only pages and the cover image
// before the first text are left out too.
QString assembleBody(const std::vector<Chapter>& chapters, int maxChars, bool skipCover,
                     const ImageResolver& imageUrl, const ChapterResolver& chapterIndex, bool& truncated) {
    static const QRegularExpression bodyStart(QStringLiteral("<body\\b[^>]*>"),
                                              QRegularExpression::CaseInsensitiveOption);
    // An image, an empty anchor (which Qt would drop), or a link.
    static const QRegularExpression markup(QStringLiteral("<img\\b[^>]*>|</img\\s*>"
                                                          "|<a\\s+(?:id|name)\\s*=\\s*([\"'])([^\"']*)\\1\\s*(?:/>|>\\s*</a>)"
                                                          "|\\bhref\\s*=\\s*([\"'])(.*?)\\3"),
                                           QRegularExpression::CaseInsensitiveOption
                                           | QRegularExpression::DotMatchesEverythingOption);
    static const QRegularExpression srcAttr(QStringLiteral("\\bsrc\\s*=\\s*([\"'])(.*?)\\1"),
                                            QRegularExpression::CaseInsensitiveOption
                                            | QRegularExpression::DotMatchesEverythingOption);
    QString out;
    truncated = false;
    bool textSeen = !skipCover;
    for(int i = 0; i < int(chapters.size()); ++i) {
        QString body = chapters[i].html;
        const auto start = bodyStart.match(body);
        if(start.hasMatch()) {
            body.remove(0, start.capturedEnd());
        }
        const qsizetype end = body.lastIndexOf(QLatin1String("</body>"), -1, Qt::CaseInsensitive);
        if(end >= 0) {
            body.truncate(end);
        }
        if(!textSeen && !hasVisibleText(body)) {
            continue; // a cover page
        }

        // Something to jump to for links to the chapter as a whole.
        out += QStringLiteral("<a name=\"%1\">&#8203;</a>").arg(chapterAnchor(i));
        qsizetype last = 0;
        qsizetype checked = 0; // body up to here has been checked for text
        auto it = markup.globalMatch(body);
        while(it.hasNext()) {
            const auto m = it.next();
            out += QStringView(body).mid(last, m.capturedStart() - last);
            last = m.capturedEnd();
            const QString tag = m.captured(0);
            if(tag.startsWith(QLatin1String("</"))) {
                continue; // </img>: the <img> it closes was rewritten as a lone tag
            }
            if(tag.startsWith(QLatin1Char('<')) && tag.at(1).toLower() == QLatin1Char('i')) { // <img>
                QString src = srcAttr.match(tag).captured(2);
                src.replace(QLatin1String("&amp;"), QLatin1String("&"));
                const QString url = imageUrl(i, src);
                if(!textSeen) {
                    textSeen = hasVisibleText(body.mid(checked, m.capturedStart() - checked));
                    checked = m.capturedStart();
                }
                if(!url.isEmpty() && !(url == kCoverId && !textSeen)) {
                    out += QLatin1String("<img src=\"") + url.toHtmlEscaped() + QLatin1String("\">");
                }
            }
            else if(tag.startsWith(QLatin1Char('<'))) { // empty anchor: give it a character to sit on
                out += QLatin1String("<a name=\"") + m.captured(2).toHtmlEscaped() + QLatin1String("\">&#8203;</a>");
            }
            else { // href
                QString value = m.captured(4);
                value.replace(QLatin1String("&amp;"), QLatin1String("&"));
                if(!value.startsWith(QLatin1Char('#')) && !hasScheme(value)) {
                    const qsizetype hash = value.indexOf(QLatin1Char('#'));
                    const int target = chapterIndex(i, hash < 0 ? value : value.left(hash));
                    if(target >= 0) {
                        value = hash < 0 ? QLatin1Char('#') + chapterAnchor(target)
                                         : value.mid(hash); // ids are kept as they are
                    }
                }
                out += QLatin1String("href=\"") + value.toHtmlEscaped() + QLatin1Char('"');
            }
        }
        out += QStringView(body).mid(last);
        textSeen = true; // this chapter has text, checked above

        if(out.size() > maxChars) {
            // Cut before a tag, not inside one.
            qsizetype cut = out.lastIndexOf(QLatin1Char('<'), maxChars);
            if(cut < maxChars / 2) {
                cut = maxChars;
            }
            out.truncate(cut);
            truncated = true;
            break;
        }
    }
    return out;
}

// The "ebook-res:N" names the final HTML still uses (a cut may drop some).
template<typename Key>
std::vector<std::pair<Key, QString>> usedImages(const std::map<Key, QString>& ids, const QString& html) {
    std::vector<std::pair<Key, QString>> used;
    for(const auto& [key, id] : ids) {
        if(html.contains(id + QLatin1Char('"'))) {
            used.emplace_back(key, id);
        }
    }
    return used;
}

#ifdef HAVE_LIBARCHIVE

// Paths inside an EPUB are relative to the file that contains them.
QString resolveZipPath(const QString& baseDir, const QString& href) {
    QString path = QUrl::fromPercentEncoding(href.section(QLatin1Char('#'), 0, 0).toUtf8());
    if(path.isEmpty()) {
        return QString();
    }
    path = path.startsWith(QLatin1Char('/')) ? path.mid(1) : baseDir + path;
    path = QDir::cleanPath(path);
    return path.startsWith(QLatin1String("../")) ? QString() : path;
}

QString dirOf(const QString& path) {
    const qsizetype slash = path.lastIndexOf(QLatin1Char('/'));
    return slash < 0 ? QString() : path.left(slash + 1);
}

// Reads the files in the zip that `wanted` accepts.
bool readZip(const QString& path, const std::function<bool(const QString&)>& wanted,
             std::map<QString, QByteArray>& files, QString& error) {
    std::unique_ptr<archive, decltype(&archive_read_free)> zip(archive_read_new(), archive_read_free);
    archive_read_support_format_zip(zip.get());
    if(archive_read_open_filename(zip.get(), QFile::encodeName(path).constData(), 64 * 1024) != ARCHIVE_OK) {
        error = QString::fromLocal8Bit(archive_error_string(zip.get()));
        return false;
    }
    archive_entry* entry;
    int ret;
    while((ret = archive_read_next_header(zip.get(), &entry)) == ARCHIVE_OK || ret == ARCHIVE_WARN) {
        const char* utf8 = archive_entry_pathname_utf8(entry);
        const QString name = utf8 ? QString::fromUtf8(utf8) : QString::fromLocal8Bit(archive_entry_pathname(entry));
        if(!wanted(name)) {
            continue; // the next header call skips the data
        }
        QByteArray data;
        char buf[64 * 1024];
        la_ssize_t n;
        while((n = archive_read_data(zip.get(), buf, sizeof(buf))) > 0 && data.size() <= kMaxEntryBytes) {
            data.append(buf, n);
        }
        if(n < 0) {
            error = QString::fromLocal8Bit(archive_error_string(zip.get()));
            return false;
        }
        if(data.size() <= kMaxEntryBytes) { // too large ones are left out
            files[name] = data;
        }
    }
    if(ret != ARCHIVE_EOF) {
        error = QString::fromLocal8Bit(archive_error_string(zip.get()));
        return false;
    }
    return true;
}

bool readEpub(const QString& path, int maxChars, const QSize& coverBox, int imageWidth, qreal dpr,
              EbookPreview& out, QString& error) {
    // First pass: the text files (container, package, chapters, stylesheets).
    std::map<QString, QByteArray> text;
    static const QRegularExpression textFile(QStringLiteral("\\.(xml|opf|ncx|x?html?|xht|css)$"),
                                             QRegularExpression::CaseInsensitiveOption);
    if(!readZip(path, [](const QString& name) { return textFile.match(name).hasMatch(); }, text, error)) {
        return false;
    }

    const auto container = text.find(QStringLiteral("META-INF/container.xml"));
    if(container == text.end()) {
        error = trEbook("Not an EPUB book: META-INF/container.xml is missing");
        return false;
    }
    QString opfPath;
    QXmlStreamReader xml(container->second);
    while(!xml.atEnd() && opfPath.isEmpty()) {
        if(xml.readNext() == QXmlStreamReader::StartElement && xml.name() == QLatin1String("rootfile")) {
            opfPath = QDir::cleanPath(xml.attributes().value(QLatin1String("full-path")).toString());
        }
    }
    const auto opf = text.find(opfPath);
    if(opf == text.end()) {
        error = trEbook("Not an EPUB book: its package file is missing");
        return false;
    }

    // The package file: metadata, the list of files and the reading order.
    struct Item {
        QString path;
        QString type;
        QString properties;
    };
    QHash<QString, Item> manifest;
    QList<Item> items; // in manifest order
    QStringList spine;
    QStringList authors;
    QString coverId;
    const QString opfDir = dirOf(opfPath);
    xml.clear();
    xml.addData(opf->second);
    while(!xml.atEnd()) {
        if(xml.readNext() != QXmlStreamReader::StartElement) {
            continue;
        }
        const auto name = xml.name();
        const auto attrs = xml.attributes();
        if(name == QLatin1String("title") && out.title.isEmpty()) {
            out.title = xml.readElementText(QXmlStreamReader::IncludeChildElements).simplified();
        }
        else if(name == QLatin1String("creator")) {
            authors << xml.readElementText(QXmlStreamReader::IncludeChildElements).simplified();
        }
        else if(name == QLatin1String("meta") && attrs.value(QLatin1String("name")) == QLatin1String("cover")) {
            coverId = attrs.value(QLatin1String("content")).toString();
        }
        else if(name == QLatin1String("item")) {
            Item item{resolveZipPath(opfDir, attrs.value(QLatin1String("href")).toString()),
                      attrs.value(QLatin1String("media-type")).toString(),
                      attrs.value(QLatin1String("properties")).toString()};
            manifest.insert(attrs.value(QLatin1String("id")).toString(), item);
            items << item;
        }
        else if(name == QLatin1String("itemref") && attrs.value(QLatin1String("linear")) != QLatin1String("no")) {
            spine << attrs.value(QLatin1String("idref")).toString();
        }
    }
    if(xml.hasError()) {
        error = trEbook("Damaged EPUB package file: %1").arg(xml.errorString());
        return false;
    }
    authors.removeAll(QString());
    out.author = authors.join(QLatin1String(", "));

    // The cover: EPUB 3 marks it, EPUB 2 names it in the metadata, and some
    // books only call the file "cover".
    QString coverPath;
    for(const Item& item : std::as_const(items)) {
        if(item.properties.split(QLatin1Char(' ')).contains(QLatin1String("cover-image"))) {
            coverPath = item.path;
            break;
        }
    }
    if(coverPath.isEmpty() && manifest.contains(coverId)
       && manifest[coverId].type.startsWith(QLatin1String("image/"))) {
        coverPath = manifest[coverId].path;
    }
    if(coverPath.isEmpty()) {
        for(const Item& item : std::as_const(items)) {
            if(item.type.startsWith(QLatin1String("image/")) && item.path.contains(QLatin1String("cover"), Qt::CaseInsensitive)) {
                coverPath = item.path;
                break;
            }
        }
    }

    std::vector<Chapter> chapters;
    QHash<QString, int> chapterOfPath;
    for(const QString& id : std::as_const(spine)) {
        const Item item = manifest.value(id);
        const auto file = text.find(item.path);
        if(file != text.end() && !chapterOfPath.contains(item.path)) {
            chapterOfPath.insert(item.path, int(chapters.size()));
            chapters.push_back({item.path, decodeHtml(file->second)});
        }
    }

    // Adobe and other DRM encrypt the chapters and list them in encryption.xml.
    // (Fonts listed there are only obfuscated, which doesn't matter here.)
    const auto encryption = text.find(QStringLiteral("META-INF/encryption.xml"));
    if(encryption != text.end()) {
        xml.clear();
        xml.addData(encryption->second);
        while(!xml.atEnd() && !out.drm) {
            if(xml.readNext() == QXmlStreamReader::StartElement && xml.name() == QLatin1String("CipherReference")) {
                const QString uri = resolveZipPath(QString(), xml.attributes().value(QLatin1String("URI")).toString());
                out.drm = chapterOfPath.contains(uri);
            }
        }
    }

    for(const Item& item : std::as_const(items)) {
        if(item.type == QLatin1String("text/css") && out.css.size() < kMaxCssChars) {
            const auto css = text.find(item.path);
            if(css != text.end()) {
                out.css += QString::fromUtf8(css->second) + QLatin1Char('\n');
            }
        }
    }

    std::map<QString, QString> imageIds; // path in the zip -> "ebook-res:N"
    if(!out.drm) {
        auto imageUrl = [&](int chapter, const QString& src) -> QString {
            if(hasScheme(src)) {
                return QString(); // web images aren't fetched
            }
            const QString p = resolveZipPath(dirOf(chapters[chapter].key), src);
            if(p.isEmpty()) {
                return QString();
            }
            if(p == coverPath) {
                return kCoverId;
            }
            const auto it = imageIds.find(p);
            if(it != imageIds.end()) {
                return it->second;
            }
            if(int(imageIds.size()) >= kMaxBookImages) {
                return QString();
            }
            const QString id = QStringLiteral("ebook-res:%1").arg(imageIds.size());
            imageIds.emplace(p, id);
            return id;
        };
        auto chapterIndex = [&](int chapter, const QString& href) {
            return chapterOfPath.value(resolveZipPath(dirOf(chapters[chapter].key), href), -1);
        };
        out.bodyHtml = assembleBody(chapters, maxChars, !coverPath.isEmpty(), imageUrl, chapterIndex, out.truncated);
    }

    // Second pass: only the images that are shown.
    const auto used = usedImages(imageIds, out.bodyHtml);
    QSet<QString> wanted;
    for(const auto& image : used) {
        wanted.insert(image.first);
    }
    if(!coverPath.isEmpty()) {
        wanted.insert(coverPath);
    }
    if(!wanted.isEmpty()) {
        std::map<QString, QByteArray> files;
        QString imageError;
        // Missing images don't stop the preview.
        readZip(path, [&](const QString& name) { return wanted.contains(name); }, files, imageError);
        if(!coverPath.isEmpty() && files.count(coverPath)) {
            out.cover = realCover(decodeImage(files[coverPath], coverBox, dpr));
        }
        if(out.cover.isNull()) {
            out.bodyHtml.remove(QLatin1String("<img src=\"") + kCoverId + QLatin1String("\">"));
        }
        for(const auto& [imagePath, id] : used) {
            const auto file = files.find(imagePath);
            if(file != files.end()) {
                const QImage image = decodeImage(file->second, QSize(imageWidth, 1 << 20), dpr);
                if(!image.isNull()) {
                    out.images.insert(id, image);
                }
            }
        }
    }
    return true;
}

#endif // HAVE_LIBARCHIVE

#ifdef HAVE_LIBMOBI

bool readMobi(const QString& path, int maxChars, const QSize& coverBox, int imageWidth, qreal dpr,
              EbookPreview& out, QString& error) {
    std::unique_ptr<MOBIData, decltype(&mobi_free)> mobi(mobi_init(), mobi_free);
    if(!mobi) {
        error = trEbook("Out of memory");
        return false;
    }
    MOBI_RET ret = mobi_load_filename(mobi.get(), QFile::encodeName(path).constData());
    if(ret != MOBI_SUCCESS) {
        error = trEbook("Not a MOBI or AZW book, or a damaged one (libmobi error %1)").arg(int(ret));
        return false;
    }
    auto takeString = [](char* s) {
        const QString str = s ? QString::fromUtf8(s).simplified() : QString();
        free(s);
        return str;
    };
    out.title = takeString(mobi_meta_get_title(mobi.get()));
    out.author = takeString(mobi_meta_get_author(mobi.get()));

    // The cover's record isn't encrypted, so DRM-protected books show it too.
    size_t coverUid = MOBI_NOTSET;
    if(MOBIExthHeader* exth = mobi_get_exthrecord_by_tag(mobi.get(), EXTH_COVEROFFSET)) {
        coverUid = mobi_decode_exthvalue(static_cast<const unsigned char*>(exth->data), exth->size);
        const size_t first = mobi_get_first_resource_record(mobi.get());
        MOBIPdbRecord* record = first != MOBI_NOTSET ? mobi_get_record_by_seqnumber(mobi.get(), first + coverUid) : nullptr;
        if(record && record->data) {
            out.cover = realCover(decodeImage(QByteArray(reinterpret_cast<const char*>(record->data),
                                                         qsizetype(record->size)), coverBox, dpr));
        }
    }
    if(mobi_is_replica(mobi.get())) {
        out.replica = true;
        return true;
    }
    if(mobi_is_encrypted(mobi.get())) {
        out.drm = true;
        return true;
    }

    std::unique_ptr<MOBIRawml, decltype(&mobi_free_rawml)> rawml(mobi_init_rawml(mobi.get()), mobi_free_rawml);
    if(!rawml) {
        error = trEbook("Out of memory");
        return false;
    }
    // No table of contents or dictionary index: only the text and resources.
    ret = mobi_parse_rawml_opt(rawml.get(), mobi.get(), false, false, true);
    if(ret != MOBI_SUCCESS) {
        error = trEbook("Cannot read the book's text (libmobi error %1)").arg(int(ret));
        return false;
    }

    // libmobi names the parts partNNNNN.html and the images resourceNNNNN.ext.
    std::vector<Chapter> chapters;
    QHash<size_t, int> chapterOfUid;
    for(MOBIPart* part = rawml->markup; part; part = part->next) {
        if(part->type == T_HTML && part->data) {
            chapterOfUid.insert(part->uid, int(chapters.size()));
            chapters.push_back({QString(), decodeHtml(QByteArray(reinterpret_cast<const char*>(part->data),
                                                                 qsizetype(part->size)))});
        }
    }
    for(MOBIPart* part = rawml->flow; part; part = part->next) {
        if(part->type == T_CSS && part->data && out.css.size() < kMaxCssChars) {
            out.css += QString::fromUtf8(reinterpret_cast<const char*>(part->data), qsizetype(part->size))
                       + QLatin1Char('\n');
        }
    }

    static const QRegularExpression resourceName(QStringLiteral("^resource(\\d+)\\.\\w+$"));
    static const QRegularExpression partName(QStringLiteral("^part(\\d+)\\.html$"));
    std::map<size_t, QString> imageIds; // resource uid -> "ebook-res:N"
    auto imageUrl = [&](int, const QString& src) -> QString {
        const auto m = resourceName.match(src);
        if(!m.hasMatch()) {
            return QString();
        }
        const size_t uid = m.captured(1).toULongLong();
        if(uid == coverUid && !out.cover.isNull()) {
            return kCoverId;
        }
        const auto it = imageIds.find(uid);
        if(it != imageIds.end()) {
            return it->second;
        }
        if(int(imageIds.size()) >= kMaxBookImages) {
            return QString();
        }
        const QString id = QStringLiteral("ebook-res:%1").arg(imageIds.size());
        imageIds.emplace(uid, id);
        return id;
    };
    auto chapterIndex = [&](int, const QString& href) {
        const auto m = partName.match(href);
        return m.hasMatch() ? chapterOfUid.value(m.captured(1).toULongLong(), -1) : -1;
    };
    out.bodyHtml = assembleBody(chapters, maxChars, !out.cover.isNull(), imageUrl, chapterIndex, out.truncated);

    for(const auto& [uid, id] : usedImages(imageIds, out.bodyHtml)) {
        const MOBIPart* part = mobi_get_resource_by_uid(rawml.get(), uid);
        if(part && part->data) {
            const QImage image = decodeImage(QByteArray(reinterpret_cast<const char*>(part->data), qsizetype(part->size)),
                                             QSize(imageWidth, 1 << 20), dpr);
            if(!image.isNull()) {
                out.images.insert(id, image);
            }
        }
    }
    return true;
}

#endif // HAVE_LIBMOBI

} // namespace

bool ebookFormatSupported(EbookFormat format) {
    switch(format) {
    case EbookFormat::Epub:
#ifdef HAVE_LIBARCHIVE
        return true;
#else
        return false;
#endif
    case EbookFormat::Mobi:
#ifdef HAVE_LIBMOBI
        return true;
#else
        return false;
#endif
    }
    return false;
}

bool readEbook(const QString& path, EbookFormat format, int maxChars, const QSize& coverBox,
               int imageWidth, qreal dpr, EbookPreview& out, QString& error) {
    switch(format) {
    case EbookFormat::Epub:
#ifdef HAVE_LIBARCHIVE
        return readEpub(path, maxChars, coverBox, imageWidth, dpr, out, error);
#else
        break;
#endif
    case EbookFormat::Mobi:
#ifdef HAVE_LIBMOBI
        return readMobi(path, maxChars, coverBox, imageWidth, dpr, out, error);
#else
        break;
#endif
    }
    Q_UNUSED(path) Q_UNUSED(maxChars) Q_UNUSED(coverBox) Q_UNUSED(imageWidth) Q_UNUSED(dpr) Q_UNUSED(out)
    error = trEbook("This build can't read this format");
    return false;
}

} // namespace PCManFM
