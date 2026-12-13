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

#ifndef PCMANFM_EBOOKREADER_H
#define PCMANFM_EBOOKREADER_H

#include <QHash>
#include <QImage>
#include <QSize>
#include <QString>

namespace PCManFM {

enum class EbookFormat {
    Epub, // needs libarchive
    Mobi  // MOBI, AZW and AZW3; needs libmobi
};

// The beginning of an e-book, extracted for the preview pane.
struct EbookPreview {
    QString title;
    QString author;
    QImage cover;           // fitted to the cover box; null if there is none
    QString css;            // the book's stylesheets
    QString bodyHtml;       // the chapters in reading order, links rewritten
    QHash<QString, QImage> images; // images used by bodyHtml, by their "ebook-res:N" name
    bool truncated = false; // bodyHtml is only the beginning of the book
    bool drm = false;       // the text is encrypted: only metadata and the cover
    bool replica = false;   // Kindle Print Replica (a PDF inside): no text
};

// Whether this build can read the format.
bool ebookFormatSupported(EbookFormat format);

// Reads up to maxChars of the book's HTML. The cover is fitted to coverBox and
// other images to imageWidth, both in device pixels; dpr is set on the images.
// Touches no GUI objects, so it can run on a background thread.
bool readEbook(const QString& path, EbookFormat format, int maxChars, const QSize& coverBox,
               int imageWidth, qreal dpr, EbookPreview& out, QString& error);

} // namespace PCManFM

#endif // PCMANFM_EBOOKREADER_H
