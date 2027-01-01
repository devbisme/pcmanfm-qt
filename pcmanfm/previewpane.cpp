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

#include "previewpane.h"
#include "ebookreader.h"

#include <QDesktopServices>
#include <QFile>
#include <QFileInfo>
#include <QAbstractTextDocumentLayout>
#include <QTextBlock>
#include <QTextBrowser>
#include <QTextDocument>
#include <QFont>
#include <QToolTip>
#include <QFontDatabase>
#include <QKeyEvent>
#include <QImage>
#include <QImageReader>
#include <QLabel>
#include <QMovie>
#include <QPainter>
#include <QMouseEvent>
#include <QSet>
#include <QStringDecoder>
#include <QThread>
#include <QtMath>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <QPlainTextEdit>
#include <QScrollArea>
#include <QScrollBar>
#include <QStyle>
#include <QToolButton>
#include <QTimer>
#include <QVBoxLayout>

#include <libfm-qt6/core/fileinfo.h>

#ifdef HAVE_POPPLER
#include <poppler-qt6.h>
#endif

namespace {
// Only the head of a large text file is shown, to keep selection changes snappy.
constexpr qint64 kMaxTextBytes = 256 * 1024;
// HTML is mostly markup (and often inline styles and scripts), so more is read.
constexpr qint64 kMaxHtmlBytes = 1024 * 1024;
// E-books are shown whole, up to this much HTML (several thousand pages); the
// document is built on a background thread and Qt lays it out in steps.
constexpr qint64 kMaxBookChars = 16 * 1024 * 1024;
constexpr int kPageSpacing = 8;
// Still images larger than this (device pixels, longest side) are decoded at
// this size instead, which bounds memory use; the pane is never that big anyway.
constexpr int kMaxImageSide = 4096;
// Pages within this many viewport heights of the visible area are rendered ahead
// of time (so scrolling looks smooth); pages farther than kDropDistance away have
// their pixmaps dropped to bound memory use.
constexpr double kPrefetchDistance = 0.5;
constexpr double kDropDistance = 3.0;
// Enough for any realistic chain of links; oldest entries are discarded beyond it.
constexpr size_t kMaxPdfHistory = 100;
}

namespace PCManFM {

// State shared between the UI and the image thread; guarded by mutex.
struct BookLoadShared {
    std::mutex mutex;
    std::condition_variable wake; // signalled on a new request or quit
    int generation = 0;     // bumped by every request and by cancelling
    bool hasRequest = false;
    QString path;
    EbookFormat format = EbookFormat::Epub;
    QSize coverBox;         // device pixels
    int imageWidth = 0;     // device pixels
    qreal dpr = 1;
    QFont font;             // the view's font, for the document built off-screen
    bool quit = false;
};

struct ImageLoadShared {
    std::mutex mutex;
    std::condition_variable wake; // signalled on a new request or quit
    int generation = 0;     // bumped by every request and by clearing the image
    bool hasRequest = false; // path is waiting to be decoded
    QString path;
    QSize vectorBox;        // SVGs are rendered to fit this box (device pixels)
    bool quit = false;
};

#ifdef HAVE_POPPLER
// State shared between the UI and the render threads; guarded by mutex.
// (Standard primitives rather than QMutex so ThreadSanitizer can check them.)
struct PdfRenderShared {
    struct Request {
        int generation;
        int pageIndex;
        double dpi;
    };
    std::mutex mutex;
    std::condition_variable wake; // signalled on new work, a closed document, or quit
    int generation = 0;     // see PreviewPane::renderGeneration_
    QSet<int> wanted;       // pages the UI still wants for this generation
    std::deque<Request> queue;
    QString path;           // the document to render from; empty if none
    int docId = 0;          // changes whenever path is (re)set
    bool quit = false;

    bool isWanted(int gen, int pageIndex) const {
        return gen == generation && wanted.contains(pageIndex);
    }
};

namespace {
// Passed through poppler to the abort callback.
struct AbortCheck {
    PdfRenderShared* shared;
    int generation;
    int pageIndex;
};

bool shouldAbortRender(const QVariant& closure) {
    auto check = reinterpret_cast<const AbortCheck*>(closure.value<quintptr>());
    std::lock_guard<std::mutex> lock(check->shared->mutex);
    return check->shared->quit || !check->shared->isWanted(check->generation, check->pageIndex);
}
}

// Body of a render thread: takes requests from the shared queue, skips ones that
// are no longer wanted, renders the rest with its own copy of the document, and
// aborts a render (through poppler's abort callback) once it stops being wanted.
// Results are delivered to the pane on the UI thread as queued calls; the pane
// joins these threads before it is destroyed.
void PreviewPane::pdfRenderLoop(PreviewPane* pane, std::shared_ptr<PdfRenderShared> shared) {
    std::unique_ptr<Poppler::Document> doc;
    int docId = -1;
    for(;;) {
        PdfRenderShared::Request req;
        QString path;
        int wantedDocId;
        {
            std::unique_lock<std::mutex> lock(shared->mutex);
            while(!shared->quit && shared->queue.empty()) {
                if(doc && shared->docId != docId) {
                    doc.reset(); // the document was closed: free its memory now
                    docId = -1;
                }
                shared->wake.wait(lock);
            }
            if(shared->quit) {
                return;
            }
            req = shared->queue.front();
            shared->queue.pop_front();
            if(!shared->isWanted(req.generation, req.pageIndex)) {
                continue;
            }
            path = shared->path;
            wantedDocId = shared->docId;
        }
        if(docId != wantedDocId) {
            doc = Poppler::Document::load(path);
            if(doc) {
                doc->setRenderHint(Poppler::Document::Antialiasing);
                doc->setRenderHint(Poppler::Document::TextAntialiasing);
            }
            docId = wantedDocId;
        }
        QImage image;
        if(std::unique_ptr<Poppler::Page> page = doc ? doc->page(req.pageIndex) : nullptr) {
            AbortCheck check{shared.get(), req.generation, req.pageIndex};
            image = page->renderToImage(req.dpi, req.dpi, -1, -1, -1, -1, Poppler::Page::Rotate0,
                                        nullptr, nullptr, &shouldAbortRender,
                                        QVariant::fromValue(reinterpret_cast<quintptr>(&check)));
        }
        {
            // Claim the request, so a duplicate (cancelled, then requested again)
            // is skipped. An aborted or no-longer-wanted render isn't reported.
            std::lock_guard<std::mutex> lock(shared->mutex);
            if(req.generation != shared->generation || !shared->wanted.remove(req.pageIndex)) {
                continue;
            }
        }
        QMetaObject::invokeMethod(pane, [pane, req, image] {
            pane->onPdfPageRendered(req.generation, req.pageIndex, image);
        }, Qt::QueuedConnection);
    }
}
#endif

PreviewPane::PreviewPane(QWidget* parent) :
    QStackedWidget(parent),
    movie_(nullptr),
    imageShared_(std::make_shared<ImageLoadShared>()),
    imageGeneration_(0),
    imageIsVector_(false),
    bookShared_(std::make_shared<BookLoadShared>()),
    bookGeneration_(0),
    splitterHandle_(nullptr),
    splitterDragging_(false),
#ifdef HAVE_POPPLER
    renderShared_(std::make_shared<PdfRenderShared>()),
    renderGeneration_(0),
#endif
    renderedWidth_(0) {

    imageThread_ = std::thread(&PreviewPane::imageLoadLoop, this, imageShared_);
    bookThread_ = std::thread(&PreviewPane::bookLoadLoop, this, bookShared_);
#ifdef HAVE_POPPLER
    const int threadCount = QThread::idealThreadCount() > 1 ? 2 : 1;
    for(int i = 0; i < threadCount; ++i) {
        renderThreads_.emplace_back(&PreviewPane::pdfRenderLoop, this, renderShared_);
    }
#endif

    messageLabel_ = new QLabel(this);
    messageLabel_->setAlignment(Qt::AlignCenter);
    messageLabel_->setWordWrap(true);
    messageLabel_->setEnabled(false); // greyed-out placeholder look
    addWidget(messageLabel_);

    textView_ = new QPlainTextEdit(this);
    textView_->setReadOnly(true);
    textView_->setLineWrapMode(QPlainTextEdit::NoWrap);
    textView_->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    addWidget(textView_);

    richTextView_ = new QTextBrowser(this);
    // Links are handled below rather than by QTextBrowser, which would try to
    // open them in the view itself.
    richTextView_->setOpenLinks(false);
    connect(richTextView_, &QTextBrowser::anchorClicked, this, [this](const QUrl& url) {
        if(url.scheme() == QLatin1String("http") || url.scheme() == QLatin1String("https")) {
            QDesktopServices::openUrl(url); // default browser, as for PDF links
        }
        else if(url.scheme().isEmpty() && url.path().isEmpty() && url.hasFragment()) {
            scrollRichTextToAnchor(url.fragment()); // link within the document
        }
        // Other links (local files, other schemes) are ignored, as in PDFs.
    });
    // Show where a web link goes before it's clicked.
    connect(richTextView_, qOverload<const QUrl&>(&QTextBrowser::highlighted), this, [this](const QUrl& url) {
        const bool web = url.scheme() == QLatin1String("http") || url.scheme() == QLatin1String("https");
        richTextView_->viewport()->setToolTip(web ? url.toString() : QString());
        if(!web) {
            QToolTip::hideText();
        }
    });
    addWidget(richTextView_);

    imageView_ = new QLabel(this);
    imageView_->setAlignment(Qt::AlignCenter);
    imageView_->setMinimumSize(1, 1); // don't let the pixmap dictate the pane's size
    addWidget(imageView_);

    imageLoadingTimer_ = new QTimer(this);
    imageLoadingTimer_->setSingleShot(true);
    imageLoadingTimer_->setInterval(200); // fast images never show it, so no flicker
    connect(imageLoadingTimer_, &QTimer::timeout, this, [this] {
        imageView_->setText(tr("Loading…"));
    });

    bookLoadingTimer_ = new QTimer(this);
    bookLoadingTimer_->setSingleShot(true);
    bookLoadingTimer_->setInterval(200);
    connect(bookLoadingTimer_, &QTimer::timeout, this, [this] {
        messageLabel_->setText(tr("Loading…"));
    });

    pdfScroll_ = new QScrollArea(this);
    pdfScroll_->setWidgetResizable(true);
    pdfScroll_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    // Always on: a scrollbar appearing after layout would shrink the viewport and
    // clip the right edge of pages that were sized for the wider viewport.
    pdfScroll_->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOn);
    pdfPages_ = new QWidget();
    pdfLayout_ = new QVBoxLayout(pdfPages_);
    pdfLayout_->setSpacing(kPageSpacing);
    pdfLayout_->setContentsMargins(kPageSpacing, kPageSpacing, kPageSpacing, kPageSpacing);
    pdfScroll_->setWidget(pdfPages_);
    addWidget(pdfScroll_);

    // Children of the scroll area, not of its viewport, so they don't scroll away.
    // Icon only; the tooltips are the only text.
    backButton_ = new QToolButton(pdfScroll_);
    backButton_->setIcon(QIcon::fromTheme(QStringLiteral("go-previous"),
                                          style()->standardIcon(QStyle::SP_ArrowBack)));
    backButton_->setToolTip(tr("Back"));
    backButton_->setToolButtonStyle(Qt::ToolButtonIconOnly);
    backButton_->hide();
    connect(backButton_, &QToolButton::clicked, this, &PreviewPane::goBackPdf);
    forwardButton_ = new QToolButton(pdfScroll_);
    forwardButton_->setIcon(QIcon::fromTheme(QStringLiteral("go-next"),
                                             style()->standardIcon(QStyle::SP_ArrowForward)));
    forwardButton_->setToolTip(tr("Forward"));
    forwardButton_->setToolButtonStyle(Qt::ToolButtonIconOnly);
    forwardButton_->hide();
    connect(forwardButton_, &QToolButton::clicked, this, &PreviewPane::goForwardPdf);
    // The mouse's Back/Forward buttons also work over the gaps between pages.
    pdfScroll_->viewport()->installEventFilter(this);
    // Home/End jump to the first/last page when the PDF view has focus.
    pdfScroll_->installEventFilter(this);

    resizeTimer_ = new QTimer(this);
    resizeTimer_->setSingleShot(true);
    resizeTimer_->setInterval(150);
    connect(resizeTimer_, &QTimer::timeout, this, &PreviewPane::relayoutForSize);

    // Zero interval: runs after pending layout/scroll events, once per event-loop pass.
    renderTimer_ = new QTimer(this);
    renderTimer_->setSingleShot(true);
    renderTimer_->setInterval(0);
    connect(renderTimer_, &QTimer::timeout, this, &PreviewPane::renderVisiblePdfPages);
    connect(pdfScroll_->verticalScrollBar(), &QScrollBar::valueChanged, renderTimer_, qOverload<>(&QTimer::start));

    showMessage(tr("No file selected"));
}

PreviewPane::~PreviewPane() {
    {
        std::lock_guard<std::mutex> lock(imageShared_->mutex);
        imageShared_->quit = true;
    }
    imageShared_->wake.notify_all();
    imageThread_.join(); // waits for an image being decoded, if any
    {
        std::lock_guard<std::mutex> lock(bookShared_->mutex);
        bookShared_->quit = true;
    }
    bookShared_->wake.notify_all();
    bookThread_.join(); // waits for a book being read, if any
#ifdef HAVE_POPPLER
    {
        std::lock_guard<std::mutex> lock(renderShared_->mutex);
        renderShared_->quit = true; // also aborts renders in progress, where poppler can
    }
    renderShared_->wake.notify_all();
    for(std::thread& thread : renderThreads_) {
        thread.join();
    }
#endif
}

// Invalidate every outstanding render request and start a new generation.
void PreviewPane::restartPdfRendering() {
#ifdef HAVE_POPPLER
    std::lock_guard<std::mutex> lock(renderShared_->mutex);
    renderGeneration_ = ++renderShared_->generation;
    renderShared_->wanted.clear();
    renderShared_->queue.clear();
#endif
}

void PreviewPane::setFile(const std::shared_ptr<const Fm::FileInfo>& file) {
    if(!file) {
        cancelBook();
        currentPath_.clear();
        showMessage(tr("No file selected"));
        return;
    }
    if(file->isDir()) {
        cancelBook();
        currentPath_.clear();
        showMessage(tr("No preview for folders"));
        return;
    }

    auto path = file->path();
    if(!path.isNative()) {
        cancelBook();
        currentPath_.clear();
        showMessage(tr("Preview is only available for local files"));
        return;
    }
    const QString localPath = QString::fromUtf8(path.localPath().get());
    if(localPath == currentPath_) {
        return; // already showing this file
    }
    currentPath_ = localPath;
    cancelBook();

    const auto& mime = file->mimeType();
    const QString mimeName = mime ? QString::fromUtf8(mime->name()) : QString();
    if(mimeName == QLatin1String("application/pdf")) {
        showPdf(localPath);
    }
    else if(mimeName == QLatin1String("image/png") || mimeName == QLatin1String("image/jpeg")
            || mimeName == QLatin1String("image/gif") || mimeName == QLatin1String("image/svg+xml")
            || mimeName == QLatin1String("image/svg+xml-compressed")
            || mimeName == QLatin1String("image/bmp") || mimeName == QLatin1String("image/x-bmp")
            || mimeName == QLatin1String("image/x-ms-bmp")
            // TIFF and WebP are read by plugins from Qt's optional imageformats module;
            // without it, the pane shows the reader's "unsupported format" error.
            || mimeName == QLatin1String("image/tiff") || mimeName == QLatin1String("image/webp")) {
        showImage(localPath);
    }
    else if(mimeName == QLatin1String("application/epub+zip")) {
        showBook(localPath, EbookFormat::Epub);
    }
    else if(mimeName == QLatin1String("application/x-mobipocket-ebook")
            || mimeName == QLatin1String("application/vnd.amazon.mobi8-ebook")
            || mimeName == QLatin1String("application/x-mobi8-ebook")
            // .azw has no type of its own in shared-mime-info.
            || localPath.endsWith(QLatin1String(".azw"), Qt::CaseInsensitive)) {
        showBook(localPath, EbookFormat::Mobi);
    }
    else if(mimeName == QLatin1String("text/markdown") || mimeName == QLatin1String("text/x-markdown")) {
        showMarkdown(localPath);
    }
    else if(mimeName == QLatin1String("text/html") || mimeName == QLatin1String("application/xhtml+xml")) {
        showHtml(localPath);
    }
    else if(file->isText()) {
        showText(localPath);
    }
    else {
        showMessage(tr("No preview available for\n%1").arg(mimeName));
    }
}

void PreviewPane::showMessage(const QString& msg) {
    messageLabel_->setText(msg);
    clearTextViews();
    clearPdf();
    clearImage();
    setCurrentWidget(messageLabel_);
}

// Read the start of a text file (up to kMaxTextBytes) as UTF-8. On failure,
// shows the error in the pane and returns false.
bool PreviewPane::readTextFile(const QString& filePath, QString& text) {
    QFile f(filePath);
    if(!f.open(QIODevice::ReadOnly)) {
        showMessage(tr("Cannot open file:\n%1").arg(f.errorString()));
        return false;
    }
    text = QString::fromUtf8(f.read(kMaxTextBytes));
    if(!f.atEnd()) {
        text += QLatin1String("\n\n") + tr("[Preview truncated]");
    }
    return true;
}

void PreviewPane::releaseBookDocument() {
    if(richTextView_->document()->property("pcmanfm-ebook").toBool()) {
        // A fresh document rather than a cleared one, so the book's settings
        // don't carry over; the book's is deleted.
        richTextView_->setDocument(new QTextDocument(richTextView_));
    }
}

void PreviewPane::clearTextViews() {
    markdownPath_.clear();
    textView_->clear();
    releaseBookDocument();
    richTextView_->clear();
    richTextView_->viewport()->setToolTip(QString());
}

void PreviewPane::showText(const QString& filePath) {
    QString text;
    if(!readTextFile(filePath, text)) {
        return;
    }
    clearPdf();
    clearImage();
    richTextView_->clear();
    textView_->setPlainText(text);
    textView_->verticalScrollBar()->setValue(0);
    textView_->horizontalScrollBar()->setValue(0);
    setCurrentWidget(textView_);
}

// Rendered with Qt's Markdown support (GitHub dialect: tables, task lists,
// strikethrough, autolinks). Images referred to by relative paths are loaded
// from the file's folder; remote images aren't fetched.
void PreviewPane::showMarkdown(const QString& filePath) {
    QString text;
    if(!readTextFile(filePath, text)) {
        return;
    }
    prepareRichTextView(filePath);
    richTextView_->document()->setMarkdown(text, QTextDocument::MarkdownDialectGitHub);
    finishRichTextView();
    markdownPath_ = filePath;
}

// Rendered by Qt's rich-text engine, which supports a subset of HTML 4 and
// CSS: no scripts are run and nothing is fetched from the network, so it's
// safe for untrusted files, but modern pages may look plainer than in a browser.
void PreviewPane::showHtml(const QString& filePath) {
    QFile f(filePath);
    if(!f.open(QIODevice::ReadOnly)) {
        showMessage(tr("Cannot open file:\n%1").arg(f.errorString()));
        return;
    }
    const QByteArray data = f.read(kMaxHtmlBytes);
    const bool truncated = !f.atEnd();
    // Honours a BOM or <meta charset>; otherwise UTF-8.
    QStringDecoder decoder = QStringDecoder::decoderForHtml(data);
    QString html = decoder.isValid() ? decoder.decode(data) : QString::fromUtf8(data);
    if(truncated) {
        html += QLatin1String("<p><i>") + tr("[Preview truncated]").toHtmlEscaped() + QLatin1String("</i></p>");
    }
    prepareRichTextView(filePath);
    richTextView_->document()->setHtml(html);
    finishRichTextView();
}

// Clear the other views and point relative image paths at the file's folder.
void PreviewPane::showBook(const QString& filePath, EbookFormat format) {
    if(!ebookFormatSupported(format)) {
        showMessage(format == EbookFormat::Epub ? tr("EPUB preview is not available:\nbuilt without libarchive")
                                                : tr("MOBI/AZW preview is not available:\nbuilt without libmobi"));
        return;
    }
    // Blank rather than the previous file's preview while this one loads.
    showMessage(QString());

    // Images are scaled to the view's width now; they're not re-fitted when the
    // pane is resized. All stack pages share the stack's size, so the hidden
    // view's size is already right.
    const qreal dpr = richTextView_->devicePixelRatioF();
    const QSize view = richTextView_->viewport()->size();
    const int margin = qCeil(richTextView_->document()->documentMargin());
    const int width = qMax(1, view.width() - 2 * margin - style()->pixelMetric(QStyle::PM_ScrollBarExtent));
    {
        std::lock_guard<std::mutex> lock(bookShared_->mutex);
        bookGeneration_ = ++bookShared_->generation;
        bookShared_->path = filePath;
        bookShared_->format = format;
        // Room for the title under the cover.
        bookShared_->coverBox = (QSizeF(width, qMax(1, view.height() * 3 / 4)) * dpr).toSize();
        bookShared_->imageWidth = qMax(1, qRound(width * dpr));
        bookShared_->dpr = dpr;
        bookShared_->font = richTextView_->font();
        bookShared_->hasRequest = true;
    }
    bookShared_->wake.notify_all();
    bookLoadingTimer_->start();
}

void PreviewPane::cancelBook() {
    bookLoadingTimer_->stop();
    std::lock_guard<std::mutex> lock(bookShared_->mutex);
    bookGeneration_ = ++bookShared_->generation; // a result in progress will be dropped
    bookShared_->hasRequest = false;
}

// The HTML shown for a book: a header with the cover, title and author, then the text.
QString PreviewPane::bookHtml(const EbookPreview& book) {
    QString css = book.css;
    css.replace(QLatin1String("</"), QLatin1String("<\\/")); // can't end the <style> element early
    // Qt indents each nested blockquote by 40 px, and old MOBI books nest them
    // to indent their tables of contents, which then overflow a narrow pane.
    // The book's own stylesheet comes after, so it can still override this.
    QString html = QLatin1String("<html><head><style>blockquote { margin-left: 1em; margin-right: 0; }\n")
                   + css + QLatin1String("</style></head><body>");
    if(!book.cover.isNull()) {
        html += QLatin1String("<p align=\"center\"><img src=\"ebook-res:cover\"></p>");
    }
    if(!book.title.isEmpty()) {
        html += QLatin1String("<h2 align=\"center\">") + book.title.toHtmlEscaped() + QLatin1String("</h2>");
    }
    if(!book.author.isEmpty()) {
        html += QLatin1String("<p align=\"center\"><i>") + book.author.toHtmlEscaped() + QLatin1String("</i></p>");
    }
    QString notice;
    if(book.drm) {
        notice = tr("This book is DRM-protected, so its text can't be shown.");
    }
    else if(book.replica) {
        notice = tr("This is a Print Replica book, which has no text to show.");
    }
    else if(book.bodyHtml.isEmpty()) {
        notice = tr("This book has no text to show.");
    }
    if(!notice.isEmpty()) {
        html += QLatin1String("<p align=\"center\"><i>") + notice.toHtmlEscaped() + QLatin1String("</i></p>");
    }
    else {
        html += QLatin1String("<hr>") + book.bodyHtml;
    }
    if(book.truncated) {
        html += QLatin1String("<p><i>") + tr("[Preview truncated: the book is too long to show whole]").toHtmlEscaped()
                + QLatin1String("</i></p>");
    }
    html += QLatin1String("</body></html>");
    return html;
}

void PreviewPane::bookLoadLoop(PreviewPane* pane, std::shared_ptr<BookLoadShared> shared) {
    for(;;) {
        QString path;
        EbookFormat format;
        QSize coverBox;
        int imageWidth;
        qreal dpr;
        QFont font;
        int gen;
        {
            std::unique_lock<std::mutex> lock(shared->mutex);
            shared->wake.wait(lock, [&] { return shared->quit || shared->hasRequest; });
            if(shared->quit) {
                return;
            }
            path = shared->path;
            format = shared->format;
            coverBox = shared->coverBox;
            imageWidth = shared->imageWidth;
            dpr = shared->dpr;
            font = shared->font;
            gen = shared->generation;
            shared->hasRequest = false;
        }
        // Owns the document until the UI thread takes it; if the result is
        // dropped (stale, or the pane is gone), the document goes with it.
        auto holder = std::make_shared<std::unique_ptr<QTextDocument>>();
        QString error;
        {
            EbookPreview book;
            if(readEbook(path, format, int(kMaxBookChars), coverBox, imageWidth, dpr, book, error)) {
                // Importing the HTML is the slow part (about 0.05 s per MB here), so
                // it's done here rather than on the UI thread. QTextDocument is
                // reentrant: one used by a single thread at a time is safe.
                auto doc = std::make_unique<QTextDocument>();
                doc->setProperty("pcmanfm-ebook", true);
                doc->setDefaultFont(font);
                doc->setBaseUrl(QUrl::fromLocalFile(QFileInfo(path).absolutePath() + QLatin1Char('/')));
                // Added before setHtml(), which looks up image sizes as it reads the HTML.
                // "ebook-res:" names have a scheme, so the base URL leaves them alone.
                if(!book.cover.isNull()) {
                    doc->addResource(QTextDocument::ImageResource, QUrl(QStringLiteral("ebook-res:cover")), book.cover);
                }
                for(auto it = book.images.cbegin(); it != book.images.cend(); ++it) {
                    doc->addResource(QTextDocument::ImageResource, QUrl(it.key()), it.value());
                }
                doc->setHtml(bookHtml(book));
                doc->moveToThread(pane->thread()); // only allowed from the thread it lives in
                *holder = std::move(doc);
            }
        }
        QMetaObject::invokeMethod(pane, [pane, gen, path, holder, error] {
            pane->onBookLoaded(gen, path, holder, error);
        }, Qt::QueuedConnection);
    }
}

void PreviewPane::onBookLoaded(int generation, const QString& filePath,
                               const std::shared_ptr<std::unique_ptr<QTextDocument>>& doc, const QString& error) {
    Q_UNUSED(filePath)
    if(generation != bookGeneration_) {
        return; // another file was selected meanwhile
    }
    bookLoadingTimer_->stop();
    if(!*doc) {
        showMessage(tr("Cannot read book:\n%1").arg(error));
        return;
    }
    clearPdf();
    clearImage();
    textView_->clear();
    // The view lays the document out in steps, so even a long book doesn't
    // block the UI. It owns the document from here, and deletes it when it's
    // replaced (see clearTextViews()).
    QTextDocument* d = doc->release();
    d->setParent(richTextView_);
    richTextView_->setDocument(d);
    finishRichTextView();
}

void PreviewPane::prepareRichTextView(const QString& filePath) {
    markdownPath_.clear();
    clearPdf();
    clearImage();
    textView_->clear();
    releaseBookDocument();
    const QString dir = QFileInfo(filePath).absolutePath();
    richTextView_->document()->setBaseUrl(QUrl::fromLocalFile(dir + QLatin1Char('/')));
    richTextView_->setSearchPaths({dir});
}

void PreviewPane::finishRichTextView() {
    // The cursor is left at the end, and the view would scroll there once shown.
    richTextView_->moveCursor(QTextCursor::Start);
    richTextView_->verticalScrollBar()->setValue(0);
    richTextView_->horizontalScrollBar()->setValue(0);
    setCurrentWidget(richTextView_);
}

// GitHub-style heading IDs, which Markdown links like [x](#some-heading) refer
// to: lower case, punctuation dropped, spaces turned into hyphens, and "-1",
// "-2"... added to repeats. Qt's Markdown import doesn't create these anchors,
// so the matching heading is looked up here.
static QString headingSlug(const QString& text) {
    QString slug;
    for(const QChar c : text.toLower()) {
        if(c.isLetterOrNumber() || c == QLatin1Char('-') || c == QLatin1Char('_')) {
            slug += c;
        }
        else if(c == QLatin1Char(' ')) {
            slug += QLatin1Char('-');
        }
    }
    return slug;
}

void PreviewPane::scrollRichTextToAnchor(const QString& anchor) {
    QTextDocument* doc = richTextView_->document();
    // An explicit anchor: <a name="..."> or an id in HTML. Checked first, as
    // scrollToAnchor() jumps to the top when there's no such anchor.
    for(QTextBlock block = doc->begin(); block.isValid(); block = block.next()) {
        for(auto it = block.begin(); !it.atEnd(); ++it) {
            if(it.fragment().charFormat().anchorNames().contains(anchor)) {
                richTextView_->scrollToAnchor(anchor);
                return;
            }
        }
    }
    const QString wanted = QUrl::fromPercentEncoding(anchor.toUtf8()).toLower();
    QHash<QString, int> seen;
    for(QTextBlock block = doc->begin(); block.isValid(); block = block.next()) {
        if(block.blockFormat().headingLevel() == 0) {
            continue;
        }
        QString slug = headingSlug(block.text());
        const int n = seen.value(slug, 0);
        seen[slug] = n + 1;
        if(n > 0) {
            slug += QLatin1Char('-') + QString::number(n);
        }
        if(slug == wanted) {
            const qreal top = doc->documentLayout()->blockBoundingRect(block).top();
            richTextView_->verticalScrollBar()->setValue(qRound(top));
            return;
        }
    }
    // No such heading: stay put. (In Markdown, HTML anchors such as
    // <a name="x"> don't work: Qt's Markdown import drops them.)
}

void PreviewPane::showPdf(const QString& filePath) {
#ifdef HAVE_POPPLER
    clearPdf();
    clearImage();
    pdfDoc_ = Poppler::Document::load(filePath);
    if(!pdfDoc_ || pdfDoc_->isLocked()) {
        showMessage(pdfDoc_ ? tr("PDF is password protected") : tr("Cannot read PDF file"));
        return;
    }
    {
        std::lock_guard<std::mutex> lock(renderShared_->mutex);
        renderShared_->path = filePath;
        ++renderShared_->docId;
    }

    const int numPages = pdfDoc_->numPages();
    pdfPageList_.reserve(numPages);
    for(int i = 0; i < numPages; ++i) {
        std::unique_ptr<Poppler::Page> page = pdfDoc_->page(i);
        QSizeF pts = page ? page->pageSizeF() : QSizeF();
        if(pts.width() <= 0 || pts.height() <= 0) {
            pts = QSizeF(612, 792); // unreadable page: reserve US Letter space
        }
        auto label = new QLabel(pdfPages_);
        label->setAlignment(Qt::AlignCenter);
        // Blank page-colored box until the page is rendered.
        label->setAutoFillBackground(true);
        label->setBackgroundRole(QPalette::Base);
        label->setMouseTracking(true);    // for the hand cursor over links
        label->installEventFilter(this);  // link hover and clicks
        pdfLayout_->addWidget(label, 0, Qt::AlignHCenter);
        pdfPageList_.push_back({label, pts, RenderStatus::Needed, false, false, {}});
    }
    pdfLayout_->addStretch();

    clearTextViews();
    setCurrentWidget(pdfScroll_);
    layoutPdfPages();
    pdfScroll_->verticalScrollBar()->setValue(0);
    renderTimer_->start(); // after the layout has positioned the placeholders
#else
    Q_UNUSED(filePath);
    showMessage(tr("PDF preview is not available\n(built without poppler-qt6)"));
#endif
}

void PreviewPane::clearPdf() {
    renderTimer_->stop();
    resizeTimer_->stop();
    while(QLayoutItem* item = pdfLayout_->takeAt(0)) {
        delete item->widget();
        delete item;
    }
    pdfPageList_.clear();
    pdfBackHistory_.clear();
    pdfForwardHistory_.clear();
    updateHistoryButtons();
#ifdef HAVE_POPPLER
    restartPdfRendering();
    if(pdfDoc_) {
        pdfDoc_.reset();
        {
            std::lock_guard<std::mutex> lock(renderShared_->mutex);
            renderShared_->path.clear();
            ++renderShared_->docId;
        }
        renderShared_->wake.notify_all(); // idle threads release their copies
    }
#endif
}

void PreviewPane::showImage(const QString& filePath) {
    clearPdf();
    clearImage();
    // Show the (empty) image view right away rather than leave the previous
    // file's preview up while this one loads.
    clearTextViews();
    setCurrentWidget(imageView_);
    const qreal dpr = imageView_->devicePixelRatioF();
    vectorBox_ = (QSizeF(imageView_->size()) * dpr).toSize()
                     .boundedTo(QSize(kMaxImageSide, kMaxImageSide)).expandedTo(QSize(1, 1));
    requestImage(filePath, vectorBox_);
    imageLoadingTimer_->start();
}

// Queue filePath for the image thread, replacing any request not yet started.
// vectorBox is only used if it turns out to be an SVG.
void PreviewPane::requestImage(const QString& filePath, const QSize& vectorBox) {
    imagePath_ = filePath;
    {
        std::lock_guard<std::mutex> lock(imageShared_->mutex);
        imageGeneration_ = ++imageShared_->generation;
        imageShared_->path = filePath;
        imageShared_->vectorBox = vectorBox;
        imageShared_->hasRequest = true;
    }
    imageShared_->wake.notify_all();
}

// Runs on imageThread_: decodes the requested images, one at a time.
void PreviewPane::imageLoadLoop(PreviewPane* pane, std::shared_ptr<ImageLoadShared> shared) {
    for(;;) {
        QString path;
        QSize vectorBox;
        int gen;
        {
            std::unique_lock<std::mutex> lock(shared->mutex);
            shared->wake.wait(lock, [&] { return shared->quit || shared->hasRequest; });
            if(shared->quit) {
                return;
            }
            path = shared->path;
            vectorBox = shared->vectorBox;
            gen = shared->generation;
            shared->hasRequest = false;
        }

        QImageReader reader(path);
        reader.setAutoTransform(true); // honour the EXIF orientation of photos
        // The type is detected from the contents, so a misnamed file still works.
        const bool vector = reader.format().startsWith("svg"); // svg or svgz
        const bool animated = !vector && reader.supportsAnimation() && reader.imageCount() > 1;
        if(vector) {
            // Rendered straight at the size it's shown at, enlarged or shrunk to
            // fit, so it's sharp at any size. (No intrinsic size: fill the box.)
            const QSize natural = reader.size();
            reader.setScaledSize(natural.isValid()
                                     ? natural.scaled(vectorBox, Qt::KeepAspectRatio).expandedTo(QSize(1, 1))
                                     : vectorBox);
        }
        else if(animated) {
            // Played by a QMovie on the UI thread; the first frame read below is
            // the fallback if that fails. (Re-open: imageCount() may have read ahead.)
            reader.setFileName(path);
        }
        else {
            const QSize fullSize = reader.size();
            if(fullSize.isValid() && qMax(fullSize.width(), fullSize.height()) > kMaxImageSide) {
                // Decoding at the reduced size is much faster for JPEGs (libjpeg scales
                // while decoding), and keeps memory bounded for every format.
                // Note: size() is before the EXIF rotation, as setScaledSize() expects.
                reader.setScaledSize(fullSize.scaled(kMaxImageSide, kMaxImageSide, Qt::KeepAspectRatio));
            }
        }
        // Can't be interrupted: a newer request waits for this one to finish.
        const QImage image = reader.read();
        const QString error = image.isNull() ? reader.errorString() : QString();

        {
            std::lock_guard<std::mutex> lock(shared->mutex);
            if(shared->quit) {
                return;
            }
            if(gen != shared->generation) {
                continue; // superseded while decoding; don't bother the UI
            }
        }
        // Queued to the UI thread; dropped by Qt if the pane is gone by then
        // (it can't be, while this thread runs: the destructor joins it first).
        QMetaObject::invokeMethod(pane, [pane, gen, path, image, animated, vector, error] {
            pane->onImageLoaded(gen, path, image, animated, vector, error);
        }, Qt::QueuedConnection);
    }
}

void PreviewPane::onImageLoaded(int generation, const QString& filePath, const QImage& image,
                                bool animated, bool vector, const QString& error) {
    if(generation != imageGeneration_ || currentWidget() != imageView_) {
        return; // another file was selected meanwhile
    }
    imageLoadingTimer_->stop();
    imageView_->clear(); // the "Loading…" text, if shown
    if(animated) {
        movie_ = new QMovie(filePath, QByteArray(), this);
        if(movie_->isValid()) {
            connect(movie_, &QMovie::frameChanged, this, [this] {
                image_ = movie_->currentImage();
                fitImage();
            });
            movie_->start();
            return;
        }
        delete movie_; // fall back to the first frame as a still image
        movie_ = nullptr;
    }
    if(image.isNull()) {
        showMessage(tr("Cannot read image:\n%1").arg(error));
        return;
    }
    image_ = image;
    imageIsVector_ = vector;
    fitImage();
}

void PreviewPane::clearImage() {
    imageLoadingTimer_->stop();
    {
        // Cancel a pending request; a result for one in progress will be dropped.
        std::lock_guard<std::mutex> lock(imageShared_->mutex);
        imageGeneration_ = ++imageShared_->generation;
        imageShared_->hasRequest = false;
    }
    imagePath_.clear();
    imageIsVector_ = false;
    if(movie_) {
        movie_->stop();
        delete movie_;
        movie_ = nullptr;
    }
    image_ = QImage();
    imageView_->clear();
}

// The image as a pixmap, over a checkerboard if it has transparency, so
// transparent parts are visible as such and dark or light shapes show up on
// any theme. pixmapDpr is the ratio the pixmap will be shown at; it keeps the
// squares the same on-screen size whatever the image's scale.
static QPixmap imagePixmap(const QImage& image, qreal pixmapDpr) {
    if(!image.hasAlphaChannel()) {
        return QPixmap::fromImage(image);
    }
    const int cell = qMax(1, qRound(8 * pixmapDpr)); // 8 logical pixels
    QPixmap tile(2 * cell, 2 * cell);
    tile.fill(QColor(0xc8, 0xc8, 0xc8));
    {
        QPainter tp(&tile);
        tp.fillRect(0, 0, cell, cell, QColor(0xa0, 0xa0, 0xa0));
        tp.fillRect(cell, cell, cell, cell, QColor(0xa0, 0xa0, 0xa0));
    }
    QImage out(image.size(), QImage::Format_RGB32);
    QPainter p(&out);
    p.fillRect(out.rect(), QBrush(tile));
    p.drawImage(0, 0, image);
    p.end();
    return QPixmap::fromImage(out);
}

// Scale the image to fit the pane, keeping its aspect ratio. It's never enlarged
// past its natural size (one image pixel per logical pixel), so icons stay sharp.
void PreviewPane::fitImage() {
    if(image_.isNull() || currentWidget() != imageView_) {
        return;
    }
    const qreal dpr = imageView_->devicePixelRatioF();
    QSize target;
    if(imageIsVector_) {
        // An SVG fills the pane. If it was rendered for a different size, show
        // the old rendering stretched for now and have it re-rendered to fit.
        target = image_.size().scaled(imageView_->size(), Qt::KeepAspectRatio).expandedTo(QSize(1, 1));
        const QSize box = (QSizeF(imageView_->size()) * dpr).toSize()
                              .boundedTo(QSize(kMaxImageSide, kMaxImageSide)).expandedTo(QSize(1, 1));
        if(box != vectorBox_) {
            vectorBox_ = box;
            requestImage(imagePath_, box);
        }
        const QSize devTarget = (QSizeF(target) * dpr).toSize();
        if(qAbs(image_.width() - devTarget.width()) > 1 || qAbs(image_.height() - devTarget.height()) > 1) {
            QPixmap pixmap = imagePixmap(
                image_.scaled(devTarget, Qt::KeepAspectRatio, Qt::SmoothTransformation), dpr);
            pixmap.setDevicePixelRatio(dpr);
            imageView_->setPixmap(pixmap);
            return;
        }
    }
    else {
        target = image_.size();
        if(target.width() > imageView_->width() || target.height() > imageView_->height()) {
            target = target.scaled(imageView_->size(), Qt::KeepAspectRatio);
        }
    }
    target = target.expandedTo(QSize(1, 1));
    // Scale down to device resolution, so the image is sharp on scaled (HiDPI)
    // screens; never scale up, which would only blur it and cost memory.
    const QSize devTarget = (QSizeF(target) * dpr).toSize();
    const QImage scaled = devTarget.width() < image_.width()
        ? image_.scaled(devTarget, Qt::KeepAspectRatio, Qt::SmoothTransformation)
        : image_;
    // Shown at (at most) the target size: the larger ratio, so rounding in
    // scaled() can't make the image overhang the pane by a pixel.
    const qreal pixmapDpr = qMax(qreal(scaled.width()) / target.width(),
                                 qreal(scaled.height()) / target.height());
    QPixmap pixmap = imagePixmap(scaled, pixmapDpr);
    pixmap.setDevicePixelRatio(pixmapDpr);
    imageView_->setPixmap(pixmap);
}

// The pane's size has settled: re-fit whatever is shown to it.
void PreviewPane::relayoutForSize() {
    if(currentWidget() == imageView_) {
        if(!splitterDragging_) {
            fitImage();
        }
    }
    else {
        relayoutPdfForWidth();
    }
}

void PreviewPane::setFonts(const QFont& documentFont, const QFont& textFont) {
    textView_->setFont(textFont);
    if(richTextView_->font() == documentFont) {
        return;
    }
    // QTextEdit passes its font on to its document's default font. Sizes the
    // document sets itself (in a book's stylesheet, say) aren't changed.
    richTextView_->setFont(documentFont);
    // Qt's Markdown import fixes heading sizes from the font it's given, so a
    // Markdown file on show is read again, at the same relative position.
    if(currentWidget() == richTextView_ && !markdownPath_.isEmpty()) {
        QScrollBar* bar = richTextView_->verticalScrollBar();
        const double frac = bar->maximum() > 0 ? double(bar->value()) / bar->maximum() : 0;
        showMarkdown(QString(markdownPath_));
        bar->setValue(qRound(frac * bar->maximum()));
    }
}

void PreviewPane::setSplitterHandle(QWidget* handle) {
    if(splitterHandle_) {
        splitterHandle_->removeEventFilter(this);
    }
    splitterHandle_ = handle;
    splitterDragging_ = false;
    if(splitterHandle_) {
        splitterHandle_->installEventFilter(this);
    }
}

// Re-fit the PDF pages to the current width, keeping the same relative position.
void PreviewPane::relayoutPdfForWidth() {
    if(splitterDragging_ || currentWidget() != pdfScroll_
       || pdfScroll_->viewport()->width() == renderedWidth_) {
        return;
    }
    QScrollBar* sb = pdfScroll_->verticalScrollBar();
    const double frac = sb->maximum() > 0 ? double(sb->value()) / sb->maximum() : 0.0;
    layoutPdfPages();
    // Apply the new page sizes now (the scroll area would otherwise do it
    // later) so the scroll range is up to date before restoring the position.
    pdfLayout_->activate();
    pdfPages_->resize(pdfScroll_->viewport()->width(),
                      qMax(pdfScroll_->viewport()->height(), pdfPages_->sizeHint().height()));
    sb->setValue(qRound(frac * sb->maximum()));
    renderTimer_->start(); // in case the value didn't change
}

void PreviewPane::layoutPdfPages() {
    // Size every placeholder for the current width. Images rendered for the old
    // width are scaled as stand-ins until the re-rendered ones arrive.
    restartPdfRendering();
    renderedWidth_ = pdfScroll_->viewport()->width();
    const int targetWidth = qMax(50, renderedWidth_ - 2 * kPageSpacing);
    for(auto& page : pdfPageList_) {
        const int h = qRound(targetWidth * page.sizePts.height() / page.sizePts.width());
        page.label->setFixedSize(targetWidth, h);
        page.status = RenderStatus::Needed;
        if(page.hasImage) {
            const QPixmap old = page.label->pixmap();
            const qreal dpr = old.devicePixelRatio();
            QPixmap scaled = old.scaled(QSize(targetWidth, h) * dpr, Qt::IgnoreAspectRatio, Qt::FastTransformation);
            scaled.setDevicePixelRatio(dpr);
            page.label->setPixmap(scaled);
        }
    }
}

void PreviewPane::renderVisiblePdfPages() {
#ifdef HAVE_POPPLER
    if(!pdfDoc_ || currentWidget() != pdfScroll_ || splitterDragging_) {
        return; // while dragging the splitter, pages are requested after release
    }
    // Bands in pdfPages_ coordinates.
    const int viewTop = pdfScroll_->verticalScrollBar()->value();
    const int viewH = pdfScroll_->viewport()->height();
    const int viewBottom = viewTop + viewH;
    const int renderTop = viewTop - int(viewH * kPrefetchDistance);
    const int renderBottom = viewBottom + int(viewH * kPrefetchDistance);
    const int keepTop = viewTop - int(viewH * kDropDistance);
    const int keepBottom = viewBottom + int(viewH * kDropDistance);

    std::vector<int> visible, prefetch; // new requests, visible pages first
    std::vector<int> cancelled;
    // Page positions are computed rather than read from the labels' geometry, which
    // is only valid once the layout has run (not yet, right after showPdf()).
    int top = pdfLayout_->contentsMargins().top();
    for(size_t i = 0; i < pdfPageList_.size(); ++i) {
        PdfPage& page = pdfPageList_[i];
        const int bottom = top + page.label->height() - 1;
        const bool inRender = bottom >= renderTop && top <= renderBottom;
        const bool inKeep = bottom >= keepTop && top <= keepBottom;
        if(inRender) {
            if(page.status == RenderStatus::Needed) {
                (bottom >= viewTop && top <= viewBottom ? visible : prefetch).push_back(int(i));
            }
        }
        else {
            if(page.status == RenderStatus::Pending) {
                page.status = RenderStatus::Needed; // scrolled away before it was drawn
                cancelled.push_back(int(i));
            }
            if(!inKeep && page.hasImage) {
                page.label->clear();
                page.hasImage = false;
                page.status = RenderStatus::Needed;
            }
        }
        top = bottom + 1 + pdfLayout_->spacing();
    }
    if(visible.empty() && prefetch.empty() && cancelled.empty()) {
        return;
    }

    const qreal dpr = devicePixelRatioF();
    auto request = [&](int i) {
        PdfPage& page = pdfPageList_[i];
        page.status = RenderStatus::Pending;
        renderShared_->wanted.insert(i);
        return PdfRenderShared::Request{renderGeneration_, i,
                                        72.0 * page.label->width() / page.sizePts.width() * dpr};
    };
    {
        std::lock_guard<std::mutex> lock(renderShared_->mutex);
        for(int i : cancelled) {
            renderShared_->wanted.remove(i); // its queued request will be skipped
        }
        // Visible pages go to the front, ahead of older look-ahead requests.
        for(auto it = visible.rbegin(); it != visible.rend(); ++it) {
            renderShared_->queue.push_front(request(*it));
        }
        for(int i : prefetch) {
            renderShared_->queue.push_back(request(i));
        }
    }
    renderShared_->wake.notify_all();
#endif
}

void PreviewPane::onPdfPageRendered(int generation, int pageIndex, const QImage& image) {
#ifdef HAVE_POPPLER
    if(generation != renderGeneration_ || pageIndex < 0 || pageIndex >= int(pdfPageList_.size())) {
        return; // for an older document or page width
    }
    PdfPage& page = pdfPageList_[pageIndex];
    if(page.status != RenderStatus::Pending) {
        return; // cancelled after the result was sent
    }
    page.status = RenderStatus::Current; // even on failure: don't retry on every scroll
    if(!image.isNull()) {
        QPixmap pixmap = QPixmap::fromImage(image);
        // Rendered at the label's width times the screen scale.
        pixmap.setDevicePixelRatio(qreal(image.width()) / page.label->width());
        page.label->setPixmap(pixmap);
        page.hasImage = true;
    }
#else
    Q_UNUSED(generation);
    Q_UNUSED(pageIndex);
    Q_UNUSED(image);
#endif
}

int PreviewPane::pdfPageIndex(const QObject* label) const {
    for(size_t i = 0; i < pdfPageList_.size(); ++i) {
        if(pdfPageList_[i].label == label) {
            return int(i);
        }
    }
    return -1;
}

// Top of a page in pdfPages_ coordinates, computed from the fixed page sizes.
int PreviewPane::pdfPageTop(int pageIndex) const {
    int top = pdfLayout_->contentsMargins().top();
    for(int i = 0; i < pageIndex; ++i) {
        top += pdfPageList_[i].label->height() + pdfLayout_->spacing();
    }
    return top;
}

const PreviewPane::PdfLink* PreviewPane::pdfLinkAt(int pageIndex, const QPoint& pos) {
#ifdef HAVE_POPPLER
    if(!pdfDoc_ || pageIndex < 0 || pageIndex >= int(pdfPageList_.size())) {
        return nullptr;
    }
    PdfPage& page = pdfPageList_[pageIndex];
    if(!page.linksLoaded) {
        page.linksLoaded = true;
        if(std::unique_ptr<Poppler::Page> pdfPage = pdfDoc_->page(pageIndex)) {
            for(const auto& link : pdfPage->links()) {
                if(!link) {
                    continue;
                }
                if(link->linkType() == Poppler::Link::Browse) {
                    // Only web links: a PDF could otherwise launch arbitrary
                    // handlers through file:, smb: or custom-scheme URLs.
                    const QUrl url(static_cast<const Poppler::LinkBrowse*>(link.get())->url());
                    const QString scheme = url.scheme().toLower();
                    if(url.isValid() && (scheme == QLatin1String("http") || scheme == QLatin1String("https"))) {
                        page.links.push_back({link->linkArea().normalized(), -1, -1.0, url});
                    }
                    continue;
                }
                if(link->linkType() != Poppler::Link::Goto) {
                    continue; // other link kinds (launch, actions, media...) are ignored
                }
                auto gotoLink = static_cast<const Poppler::LinkGoto*>(link.get());
                if(gotoLink->isExternal()) {
                    continue; // points into another file
                }
                Poppler::LinkDestination dest = gotoLink->destination();
                int target = dest.pageNumber();
                double top = dest.isChangeTop() ? dest.top() : -1.0;
                if(target <= 0 && !dest.destinationName().isEmpty()) {
                    // Named destination that wasn't resolved when the link was read.
                    if(auto named = pdfDoc_->linkDestination(dest.destinationName())) {
                        target = named->pageNumber();
                        top = named->isChangeTop() ? named->top() : -1.0;
                    }
                }
                if(target >= 1 && target <= int(pdfPageList_.size())) {
                    page.links.push_back({link->linkArea().normalized(), target - 1, top, QUrl()});
                }
            }
        }
    }
    const QSize sz = page.label->size();
    if(sz.isEmpty()) {
        return nullptr;
    }
    const QPointF norm(double(pos.x()) / sz.width(), double(pos.y()) / sz.height());
    for(const PdfLink& link : page.links) {
        if(link.area.contains(norm)) {
            return &link;
        }
    }
#else
    Q_UNUSED(pageIndex);
    Q_UNUSED(pos);
#endif
    return nullptr;
}

void PreviewPane::goToPdfPage(int pageIndex, double top) {
    int y = pdfPageTop(pageIndex);
    if(top >= 0.0) {
        y += qRound(qBound(0.0, top, 1.0) * pdfPageList_[pageIndex].label->height());
    }
    // A little space above the target so its edge stays visible.
    pdfScroll_->verticalScrollBar()->setValue(y - kPageSpacing);
}

// Inverse of goToPdfPage(): what's at the top of the viewport now.
PreviewPane::PdfPos PreviewPane::currentPdfPos() const {
    const int y = pdfScroll_->verticalScrollBar()->value() + kPageSpacing;
    int page = 0;
    for(int i = int(pdfPageList_.size()) - 1; i > 0; --i) {
        if(pdfPageTop(i) <= y) {
            page = i;
            break;
        }
    }
    const int h = pdfPageList_.empty() ? 0 : pdfPageList_[page].label->height();
    const double frac = h > 0 ? qBound(0.0, double(y - pdfPageTop(page)) / h, 1.0) : 0.0;
    return {page, frac};
}

void PreviewPane::pushPdfPos(std::vector<PdfPos>& stack, const PdfPos& pos) {
    stack.push_back(pos);
    if(stack.size() > kMaxPdfHistory) {
        stack.erase(stack.begin());
    }
}

// Back and Forward are the same move with the stacks swapped: leave the current
// position on one stack and go to the top of the other.
void PreviewPane::stepPdfHistory(std::vector<PdfPos>& from, std::vector<PdfPos>& to) {
    if(from.empty()) {
        return;
    }
    const PdfPos pos = from.back();
    from.pop_back();
    pushPdfPos(to, currentPdfPos());
    if(pos.page < int(pdfPageList_.size())) {
        goToPdfPage(pos.page, pos.frac);
    }
    updateHistoryButtons();
}

void PreviewPane::goBackPdf() {
    stepPdfHistory(pdfBackHistory_, pdfForwardHistory_);
}

void PreviewPane::goForwardPdf() {
    stepPdfHistory(pdfForwardHistory_, pdfBackHistory_);
}

void PreviewPane::updateHistoryButtons() {
    const bool show = !pdfBackHistory_.empty() || !pdfForwardHistory_.empty();
    backButton_->setVisible(show);
    forwardButton_->setVisible(show);
    if(show) {
        backButton_->setEnabled(!pdfBackHistory_.empty());
        forwardButton_->setEnabled(!pdfForwardHistory_.empty());
        backButton_->adjustSize();
        forwardButton_->adjustSize();
        backButton_->move(kPageSpacing, kPageSpacing);
        forwardButton_->move(backButton_->geometry().right() + 1 + kPageSpacing / 2, kPageSpacing);
        backButton_->raise();
        forwardButton_->raise();
    }
}

bool PreviewPane::eventFilter(QObject* watched, QEvent* event) {
    // Home/End on the focused PDF view: first/last page. (The text view already
    // scrolls to its top/bottom on these keys.)
    if(watched == pdfScroll_ && event->type() == QEvent::KeyPress && !pdfPageList_.empty()) {
        auto ke = static_cast<QKeyEvent*>(event);
        if(ke->modifiers() == Qt::NoModifier || ke->modifiers() == Qt::KeypadModifier) {
            if(ke->key() == Qt::Key_Home) {
                goToPdfPage(0, -1.0);
                return true;
            }
            if(ke->key() == Qt::Key_End) {
                goToPdfPage(int(pdfPageList_.size()) - 1, -1.0);
                return true;
            }
        }
    }

    // Splitter handle: hold off re-layout and rendering until the drag ends.
    if(watched == splitterHandle_ && splitterHandle_) {
        if(event->type() == QEvent::MouseButtonPress
           && static_cast<QMouseEvent*>(event)->button() == Qt::LeftButton) {
            splitterDragging_ = true;
            resizeTimer_->stop();
            // Keep the page container at its current size during the drag. Otherwise
            // every mouse move re-runs its layout, repositioning one widget per page,
            // which makes the handle lag for long PDFs.
            pdfScroll_->setWidgetResizable(false);
        }
        else if(event->type() == QEvent::MouseButtonRelease
                && static_cast<QMouseEvent*>(event)->button() == Qt::LeftButton
                && splitterDragging_) {
            splitterDragging_ = false;
            pdfScroll_->setWidgetResizable(true);
            relayoutForSize();  // no-op for a PDF if the width didn't change
            renderTimer_->start();  // pages that came into view meanwhile
        }
        return false; // the splitter still handles the drag itself
    }

    // Mouse Back/Forward buttons anywhere over the PDF (pages or the gaps between them).
    if(event->type() == QEvent::MouseButtonRelease
       && (watched == pdfScroll_->viewport() || pdfPageIndex(watched) >= 0)) {
        const Qt::MouseButton button = static_cast<QMouseEvent*>(event)->button();
        if(button == Qt::BackButton) {
            goBackPdf();
            return true;
        }
        if(button == Qt::ForwardButton) {
            goForwardPdf();
            return true;
        }
    }

    switch(event->type()) {
    case QEvent::MouseMove: {
        auto label = qobject_cast<QLabel*>(watched);
        const int idx = pdfPageIndex(watched);
        if(label && idx >= 0) {
            auto me = static_cast<QMouseEvent*>(event);
            if(const PdfLink* link = pdfLinkAt(idx, me->position().toPoint())) {
                label->setCursor(Qt::PointingHandCursor);
                // Show where a web link leads before it's clicked.
                label->setToolTip(link->url.isEmpty() ? QString() : link->url.toDisplayString());
            }
            else {
                label->unsetCursor();
                label->setToolTip(QString());
            }
        }
        break;
    }
    case QEvent::MouseButtonRelease: {
        auto me = static_cast<QMouseEvent*>(event);
        const int idx = pdfPageIndex(watched);
        if(idx >= 0 && me->button() == Qt::LeftButton) {
            if(const PdfLink* link = pdfLinkAt(idx, me->position().toPoint())) {
                if(!link->url.isEmpty()) {
                    QDesktopServices::openUrl(link->url); // default browser
                }
                else {
                    // A new branch of navigation: forward history no longer applies.
                    pushPdfPos(pdfBackHistory_, currentPdfPos());
                    pdfForwardHistory_.clear();
                    goToPdfPage(link->targetPage, link->targetTop);
                    updateHistoryButtons();
                }
                return true;
            }
        }
        break;
    }
    default:
        break;
    }
    return QStackedWidget::eventFilter(watched, event);
}

void PreviewPane::resizeEvent(QResizeEvent* event) {
    QStackedWidget::resizeEvent(event);
    if(currentWidget() == pdfScroll_ && !splitterDragging_) {
        resizeTimer_->start();   // width change: re-layout after resizing settles
        renderTimer_->start();   // height change: more pages may now be visible
    }
    else if(currentWidget() == imageView_ && !splitterDragging_) {
        resizeTimer_->start();   // re-fit the image after resizing settles
    }
}

} // namespace PCManFM

