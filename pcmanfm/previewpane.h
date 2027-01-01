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

#ifndef FM_PREVIEWPANE_H
#define FM_PREVIEWPANE_H

#include <QImage>
#include <QStackedWidget>
#include <QString>
#include <QRectF>
#include <QSizeF>
#include <QUrl>
#include <memory>
#include <thread>
#include <vector>

class QLabel;
class QMovie;
class QPlainTextEdit;
class QTextBrowser;
class QTextDocument;
class QScrollArea;
class QTimer;
class QToolButton;
class QVBoxLayout;

namespace Fm {
class FileInfo;
}

#ifdef HAVE_POPPLER
namespace Poppler {
class Document;
}
#endif

namespace PCManFM {

struct ImageLoadShared;
struct BookLoadShared;
struct EbookPreview;
enum class EbookFormat;
#ifdef HAVE_POPPLER
struct PdfRenderShared;
#endif

// Shows the contents of the highlighted file: plain text for text files,
// rendered Markdown and HTML (Qt's rich-text subset: no scripts, nothing
// fetched from the network), EPUB/MOBI/AZW e-books whole, with their
// cover (EPUB needs libarchive and MOBI/AZW libmobi at build time),
// PNG/JPEG/GIF/SVG/BMP/TIFF/WebP images scaled to fit (animated GIFs and WebPs
// play; only the first page of a TIFF is shown), and rendered pages for PDFs
// (PDF needs poppler-qt6 at build time; see HAVE_POPPLER).
class PreviewPane : public QStackedWidget {
    Q_OBJECT

public:
    explicit PreviewPane(QWidget* parent = nullptr);
    ~PreviewPane() override;

    // Show a preview of the file, or a placeholder message if it can't be previewed.
    // Passing nullptr clears the pane.
    void setFile(const std::shared_ptr<const Fm::FileInfo>& file);

    // The splitter handle that resizes this pane. While it is being dragged the
    // contents are left as they are; they're re-fitted when the button is released.
    void setSplitterHandle(QWidget* handle);

    // Fonts for Markdown, HTML and e-books, and for text files. A book or
    // document already shown is re-laid out in the new font.
    void setFonts(const QFont& documentFont, const QFont& textFont);

protected:
    void resizeEvent(QResizeEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    void showMessage(const QString& msg);
    void showText(const QString& filePath);
    void showMarkdown(const QString& filePath);
    void showHtml(const QString& filePath);
    void prepareRichTextView(const QString& filePath);
    void finishRichTextView();
    bool readTextFile(const QString& filePath, QString& text);
    void clearTextViews();
    void releaseBookDocument();
    void scrollRichTextToAnchor(const QString& anchor);
    void showBook(const QString& filePath, EbookFormat format);
    void cancelBook();
    void onBookLoaded(int generation, const QString& filePath,
                      const std::shared_ptr<std::unique_ptr<QTextDocument>>& doc, const QString& error);
    static QString bookHtml(const EbookPreview& book);
    static void bookLoadLoop(PreviewPane* pane, std::shared_ptr<BookLoadShared> shared);
    void showPdf(const QString& filePath);
    void clearPdf();
    void showImage(const QString& filePath);
    void clearImage();
    void requestImage(const QString& filePath, const QSize& vectorBox);
    void onImageLoaded(int generation, const QString& filePath, const QImage& image,
                       bool animated, bool vector, const QString& error);
    static void imageLoadLoop(PreviewPane* pane, std::shared_ptr<ImageLoadShared> shared);
    void fitImage();
    void relayoutForSize();
    void layoutPdfPages();
    void renderVisiblePdfPages();
    void onPdfPageRendered(int generation, int pageIndex, const QImage& image);
    void restartPdfRendering();
#ifdef HAVE_POPPLER
    static void pdfRenderLoop(PreviewPane* pane, std::shared_ptr<PdfRenderShared> shared);
#endif
    void relayoutPdfForWidth();
    int pdfPageIndex(const QObject* label) const;
    int pdfPageTop(int pageIndex) const;
    struct PdfLink;
    const PdfLink* pdfLinkAt(int pageIndex, const QPoint& pos);
    void goToPdfPage(int pageIndex, double top);
    struct PdfPos;
    PdfPos currentPdfPos() const;
    void goBackPdf();
    void goForwardPdf();
    void stepPdfHistory(std::vector<PdfPos>& from, std::vector<PdfPos>& to);
    static void pushPdfPos(std::vector<PdfPos>& stack, const PdfPos& pos);
    void updateHistoryButtons();

    QLabel* messageLabel_;
    QPlainTextEdit* textView_;
    QTextBrowser* richTextView_;
    QLabel* imageView_;
    QImage image_;          // still image, or the current frame of movie_
    QMovie* movie_;         // animated GIF or WebP being played; nullptr otherwise
    // Images are decoded on a background thread so big ones don't block the UI.
    // It takes one request at a time; a newer request replaces one not yet
    // started, and results for anything but the latest request are dropped.
    std::shared_ptr<ImageLoadShared> imageShared_;
    std::thread imageThread_;
    int imageGeneration_;   // tags the latest request; see ImageLoadShared
    QTimer* imageLoadingTimer_; // shows "Loading…" if decoding takes a while
    QString imagePath_;     // the image file shown or being loaded
    bool imageIsVector_;    // SVG: re-rendered for each new pane size instead of scaled
    QSize vectorBox_;       // device-pixel box the SVG was last requested to fit
    // E-books are unpacked on their own background thread, which works like the
    // image one: the latest request wins and stale results are dropped.
    std::shared_ptr<BookLoadShared> bookShared_;
    std::thread bookThread_;
    int bookGeneration_;
    QTimer* bookLoadingTimer_; // shows "Loading…" if the book takes a while
    QScrollArea* pdfScroll_;
    QWidget* pdfPages_;
    QVBoxLayout* pdfLayout_;
    QTimer* resizeTimer_;   // debounces PDF re-layout / image re-fit while the pane is resized
    QWidget* splitterHandle_;  // see setSplitterHandle(); owned by the splitter
    bool splitterDragging_;    // true while splitterHandle_ is held down
    QTimer* renderTimer_;   // coalesces scroll events into one render pass

    // A clickable link on a page: either in-document ("go to") or a web URL.
    struct PdfLink {
        QRectF area;        // on the source page, normalized to 0..1
        int targetPage;     // 0-based page index; -1 for a web link
        double targetTop;   // normalized 0..1 position on the target page; < 0 if unspecified
        QUrl url;           // http(s) URL for a web link; empty for a go-to link
    };
    // One entry per PDF page. Every page gets a correctly sized placeholder label
    // so the scroll range is right; only pages near the viewport hold a pixmap.
    enum class RenderStatus {
        Needed,             // no image for the current width (yet)
        Pending,            // requested from the render thread
        Current             // done for the current width (possibly failed: no retry)
    };
    struct PdfPage {
        QLabel* label;
        QSizeF sizePts;     // page size in points (1/72 inch)
        RenderStatus status;
        bool hasImage;      // the label shows an image, possibly a scaled stale one
        bool linksLoaded;   // links are read from the document on first hover/click
        std::vector<PdfLink> links;
    };
    std::vector<PdfPage> pdfPageList_;

    // Browser-style history of go-to link navigation, most recent last in each.
    // Positions are page + fraction so they stay valid when the pane is resized.
    struct PdfPos {
        int page;           // 0-based page index
        double frac;        // 0..1 position within that page
    };
    std::vector<PdfPos> pdfBackHistory_;
    std::vector<PdfPos> pdfForwardHistory_; // filled by Back, cleared by following a link
    // Arrow buttons floating over the PDF view; shown once there's any history.
    QToolButton* backButton_;
    QToolButton* forwardButton_;
#ifdef HAVE_POPPLER
    std::unique_ptr<Poppler::Document> pdfDoc_;  // UI thread: page sizes and links
    // Pages are rendered on background threads, each with its own copy of the
    // document (poppler documents aren't safe to share between threads), so slow
    // pages never block the UI. They take requests from a shared queue; requests
    // and results are tagged with a generation that changes whenever the document
    // or the page width does, and stale ones are dropped. There are two threads so
    // that a stale page that poppler can't abort promptly (one huge image, say)
    // doesn't hold up the pages that are wanted now.
    std::vector<std::thread> renderThreads_;
    std::shared_ptr<PdfRenderShared> renderShared_;
    int renderGeneration_;
#endif

    QString currentPath_;   // local path of the file now shown ("" if none)
    QString markdownPath_;  // the Markdown file in the rich-text view, if any
    int renderedWidth_;     // viewport width the PDF pages were last laid out for
};

} // namespace PCManFM

#endif // FM_PREVIEWPANE_H
