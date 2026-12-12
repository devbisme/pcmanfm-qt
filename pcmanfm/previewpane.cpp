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

#include <QDesktopServices>
#include <QFile>
#include <QFontDatabase>
#include <QKeyEvent>
#include <QLabel>
#include <QMouseEvent>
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
constexpr int kPageSpacing = 8;
// Pages within this many viewport heights of the visible area are rendered ahead
// of time (so scrolling looks smooth); pages farther than kDropDistance away have
// their pixmaps dropped to bound memory use.
constexpr double kPrefetchDistance = 0.5;
constexpr double kDropDistance = 3.0;
// Enough for any realistic chain of links; oldest entries are discarded beyond it.
constexpr size_t kMaxPdfHistory = 100;
}

namespace PCManFM {

PreviewPane::PreviewPane(QWidget* parent) :
    QStackedWidget(parent),
    splitterHandle_(nullptr),
    splitterDragging_(false),
    renderedWidth_(0) {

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
    connect(resizeTimer_, &QTimer::timeout, this, &PreviewPane::relayoutPdfForWidth);

    // Zero interval: runs after pending layout/scroll events, once per event-loop pass.
    renderTimer_ = new QTimer(this);
    renderTimer_->setSingleShot(true);
    renderTimer_->setInterval(0);
    connect(renderTimer_, &QTimer::timeout, this, &PreviewPane::renderVisiblePdfPages);
    connect(pdfScroll_->verticalScrollBar(), &QScrollBar::valueChanged, renderTimer_, qOverload<>(&QTimer::start));

    showMessage(tr("No file selected"));
}

PreviewPane::~PreviewPane() = default;

void PreviewPane::setFile(const std::shared_ptr<const Fm::FileInfo>& file) {
    if(!file) {
        currentPath_.clear();
        showMessage(tr("No file selected"));
        return;
    }
    if(file->isDir()) {
        currentPath_.clear();
        showMessage(tr("No preview for folders"));
        return;
    }

    auto path = file->path();
    if(!path.isNative()) {
        currentPath_.clear();
        showMessage(tr("Preview is only available for local files"));
        return;
    }
    const QString localPath = QString::fromUtf8(path.localPath().get());
    if(localPath == currentPath_) {
        return; // already showing this file
    }
    currentPath_ = localPath;

    const auto& mime = file->mimeType();
    const QString mimeName = mime ? QString::fromUtf8(mime->name()) : QString();
    if(mimeName == QLatin1String("application/pdf")) {
        showPdf(localPath);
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
    textView_->clear();
    clearPdf();
    setCurrentWidget(messageLabel_);
}

void PreviewPane::showText(const QString& filePath) {
    QFile f(filePath);
    if(!f.open(QIODevice::ReadOnly)) {
        showMessage(tr("Cannot open file:\n%1").arg(f.errorString()));
        return;
    }
    QByteArray data = f.read(kMaxTextBytes);
    QString text = QString::fromUtf8(data);
    if(!f.atEnd()) {
        text += QLatin1Char('\n') + tr("[Preview truncated]");
    }
    clearPdf();
    textView_->setPlainText(text);
    textView_->verticalScrollBar()->setValue(0);
    textView_->horizontalScrollBar()->setValue(0);
    setCurrentWidget(textView_);
}

void PreviewPane::showPdf(const QString& filePath) {
#ifdef HAVE_POPPLER
    clearPdf();
    pdfDoc_ = Poppler::Document::load(filePath);
    if(!pdfDoc_ || pdfDoc_->isLocked()) {
        showMessage(pdfDoc_ ? tr("PDF is password protected") : tr("Cannot read PDF file"));
        return;
    }
    pdfDoc_->setRenderHint(Poppler::Document::Antialiasing);
    pdfDoc_->setRenderHint(Poppler::Document::TextAntialiasing);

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
        pdfPageList_.push_back({label, pts, false, false, {}});
    }
    pdfLayout_->addStretch();

    textView_->clear();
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
    pdfDoc_.reset();
#endif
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
    // Size every placeholder for the current width. Existing pixmaps are for the
    // old width, so they're dropped and re-rendered on demand.
    renderedWidth_ = pdfScroll_->viewport()->width();
    const int targetWidth = qMax(50, renderedWidth_ - 2 * kPageSpacing);
    for(auto& page : pdfPageList_) {
        const int h = qRound(targetWidth * page.sizePts.height() / page.sizePts.width());
        page.label->setFixedSize(targetWidth, h);
        page.label->clear();
        page.rendered = false;
    }
}

void PreviewPane::renderVisiblePdfPages() {
#ifdef HAVE_POPPLER
    if(!pdfDoc_ || currentWidget() != pdfScroll_ || splitterDragging_) {
        return; // while dragging the splitter, pages are drawn after release
    }
    // Visible band in pdfPages_ coordinates.
    const int viewTop = pdfScroll_->verticalScrollBar()->value();
    const int viewH = pdfScroll_->viewport()->height();
    const int renderTop = viewTop - int(viewH * kPrefetchDistance);
    const int renderBottom = viewTop + viewH + int(viewH * kPrefetchDistance);
    const int keepTop = viewTop - int(viewH * kDropDistance);
    const int keepBottom = viewTop + viewH + int(viewH * kDropDistance);
    const qreal dpr = devicePixelRatioF();

    // Page positions are computed rather than read from the labels' geometry, which
    // is only valid once the layout has run (not yet, right after showPdf()).
    int top = pdfLayout_->contentsMargins().top();
    for(size_t i = 0; i < pdfPageList_.size(); ++i) {
        PdfPage& page = pdfPageList_[i];
        const QRect geom(0, top, page.label->width(), page.label->height());
        top += geom.height() + pdfLayout_->spacing();
        const bool near = geom.bottom() >= renderTop && geom.top() <= renderBottom;
        if(near && !page.rendered) {
            page.rendered = true; // even on failure: don't retry on every scroll
            std::unique_ptr<Poppler::Page> pdfPage = pdfDoc_->page(int(i));
            if(!pdfPage) {
                continue;
            }
            const double dpi = 72.0 * geom.width() / page.sizePts.width() * dpr;
            QImage img = pdfPage->renderToImage(dpi, dpi);
            if(!img.isNull()) {
                img.setDevicePixelRatio(dpr);
                page.label->setPixmap(QPixmap::fromImage(img));
            }
        }
        else if(page.rendered && (geom.bottom() < keepTop || geom.top() > keepBottom)) {
            page.label->clear();
            page.rendered = false;
        }
    }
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
        }
        else if(event->type() == QEvent::MouseButtonRelease
                && static_cast<QMouseEvent*>(event)->button() == Qt::LeftButton
                && splitterDragging_) {
            splitterDragging_ = false;
            relayoutPdfForWidth();  // no-op if the width didn't change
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
}

} // namespace PCManFM
