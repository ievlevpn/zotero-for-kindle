#include "screens/reader_menus.h"

#include <algorithm>
#include <cmath>

#include "app/settings_store.h"
#include "docs/fonts.h"
#include "platform/lipc.h"
#include "screens/annotation_bar.h"
#include "screens/book_notes.h"
#include "screens/book_search.h"
#include "screens/contents.h"
#include "screens/goto_page.h"
#include "screens/reader.h"
#include "ui/metrics.h"
#include "ui/paint.h"
#include "ui/text.h"
#include "ui/theme.h"
#include "ui/widgets.h"

namespace zk {

using namespace theme;

namespace {

int W() { return metrics().width; }
int H() { return metrics().height; }
constexpr int kTopH = 140, kPanelH = 380, kLightH = 170;
const char* kButtons[] = {"Contents", "Notes", "Display", "Light", "Zoom area", "Mark area", "Add note", "Save"};
constexpr int kMaxLight = 24;  // com.lab126.powerd flIntensity range on the PW5
constexpr int kDisplayH = 580;
const char* kMarginNames[] = {"Narrow", "Normal", "Wide", "Extra wide"};
const int kSpacings[] = {100, 120, 140};
constexpr double kMinSize = 7, kMaxSize = 16, kSizeStep = 0.5;

}  // namespace

Rect ReaderMenus::topBarRect() { return {0, 0, W(), kTopH}; }
Rect ReaderMenus::panelRect() { return {0, H() - kPanelH, W(), kPanelH}; }
Rect ReaderMenus::backRect() { return {0, 0, 320, kTopH}; }
Rect ReaderMenus::scratchIconRect() const {
    if (!reader_.scribbleAvailable()) return {};
    const int nextX = showsPenOptions() ? activePenIconRect().x : activeSearchRect().x;
    return {nextX - 95, 30, 80, 80};
}
Rect ReaderMenus::penIconRect() { return {W() - kMargin - 375, 30, 80, 80}; }
Rect ReaderMenus::activePenIconRect() const { return {activeSearchRect().x - 95, 30, 80, 80}; }
Rect ReaderMenus::searchRect() { return {W() - kMargin - 280, 30, 80, 80}; }
Rect ReaderMenus::activeSearchRect() const {
    return reader_.preview() ? Rect{W() - kMargin - 185, 30, 80, 80} : searchRect();
}
Rect ReaderMenus::syncIconRect() { return {W() - kMargin - 185, 30, 80, 80}; }
Rect ReaderMenus::contentsIconRect() { return {W() - kMargin - 90, 30, 90, 80}; }
Rect ReaderMenus::zoomAreaRect() { return buttonRect(4, 7); }
Rect ReaderMenus::markAreaRect() { return buttonRect(5, 7); }
Rect ReaderMenus::addNoteRect() { return buttonRect(6, 7); }
Rect ReaderMenus::sliderRect() { return {kMargin, H() - kPanelH + 100, W() - 2 * kMargin, 70}; }
Rect ReaderMenus::sliderHitRect() {
    const Rect s = sliderRect();
    return {s.x - 30, s.y - 15, s.w + 60, s.h + 30};
}
Rect ReaderMenus::pageLabelRect() { return {W() - kMargin - 380, H() - kPanelH + 30, 380, 50}; }
Rect ReaderMenus::buttonRect(int i, int count) {
    // One row of icon-over-label cells, as many as there are; seven (a PDF) reach further out, so
    // that their labels still fit on the KT4.
    constexpr int gap = 12;
    const int inset = count > 6 ? kMargin / 2 : kMargin;
    const int w = (W() - 2 * inset + gap) / count;
    return {inset + i * w, H() - kPanelH + 200, w - gap, 140};
}
int ReaderMenus::buttonCount() const { return static_cast<int>(buttonKinds().size()); }
std::vector<int> ReaderMenus::buttonKinds() const {
    if (reader_.preview()) return reader_.previewCanSave() ? std::vector<int>{0, 2, 3, 7} : std::vector<int>{0, 2, 3};
    return reader_.type() == DocType::Pdf ? std::vector<int>{0, 1, 2, 3, 4, 5, 6} : std::vector<int>{0, 1, 2, 3};
}
Rect ReaderMenus::cell(int kind) const {
    const auto kinds = buttonKinds();
    for (size_t i = 0; i < kinds.size(); ++i)
        if (kinds[i] == kind) return buttonRect(static_cast<int>(i), static_cast<int>(kinds.size()));
    return {};
}
Rect ReaderMenus::lightPanelRect() { return {0, H() - kPanelH - kLightH, W(), kLightH}; }
Rect ReaderMenus::lightSliderRect() { return {kMargin + 120, H() - kPanelH - kLightH + 50, W() - 2 * kMargin - 240, 70}; }

// Display panel layout:
// - EPUB/HTML: 6 rows (Font, Size, Margins, Spacing, Contrast, Orientation) + optional Color.
// - PDF:  3 rows (View, Contrast, Orientation) + optional Color = 370 (+110) px (no pen controls here!).
// Compacts row height/step cleanly in landscape on shorter screens so rows never overlap the top bar.
namespace {
struct DisplayLayout {
    int padTop = 24, rowH = 90, step = 110, rows = 6, totalH = kDisplayH;
};

DisplayLayout displayLayoutForRows(int rows) {
    const int fullH = 24 + rows * 110 + 6;
    if (H() - kPanelH - fullH >= kTopH) return {24, 90, 110, rows, fullH};
    const int avail = std::max(rows * 64 + 20, H() - kPanelH - kTopH);
    const int step = std::min(110, (avail - 20) / rows);
    const int rowH = std::max(52, step - 12);
    const int padTop = std::max(8, (avail - rows * step + (step - rowH)) / 2);
    const int totalH = std::min(fullH, avail);
    return {padTop, rowH, step, rows, totalH};
}

DisplayLayout displayLayout() { return displayLayoutForRows(metrics().colorPanel ? 7 : 6); }
DisplayLayout pdfDisplayLayout() { return displayLayoutForRows(metrics().colorPanel ? 4 : 3); }

int displayRowY(int row) {
    const DisplayLayout dl = displayLayout();
    return H() - kPanelH - dl.totalH + dl.padTop + row * dl.step;
}

int pdfRowY(int row) {
    const DisplayLayout dl = pdfDisplayLayout();
    return H() - kPanelH - dl.totalH + dl.padTop + row * dl.step;
}

// Unified Pen & Highlight panel layout (docked above panelRect()).
// Top section: PEN ACTIONS (Pen + Side button, both PDF and EPUB).
// Bottom section: COLOURS & INK (Highlight colour on both; Ink width + Ink colour on PDF).
struct PenPanelLayout {
    Rect bounds;
    int labelW = 220;
    int padX = kMargin;
    int rowH = 74;
    int dotRowH = 108;
    int dotR = 25;
    int kickerH = 28;
    int actionsKickerY = 0;
    int penModeY = 0;
    int sideBtnY = 0;
    int divY = 0;
    int styleKickerY = 0;
    int hlDotsY = 0;
    int penWidthY = 0;
    int inkDotsY = 0;
};

PenPanelLayout penPanelLayout(bool isPdf) {
    PenPanelLayout l;
    l.padX = kMargin;
    l.labelW = std::min(220, std::max(150, (W() - 2 * l.padX) / 5));
    const int avail = std::max(240, H() - kPanelH - kTopH);
    const int fullH = isPdf ? 604 : 350;
    const bool compact = fullH > avail;
    l.rowH = compact ? std::min(62, std::max(48, (avail - 260) / 3)) : 74;
    l.dotRowH = compact ? 84 : 108;
    l.dotR = compact ? 20 : 25;
    l.kickerH = compact ? 22 : 28;
    const int gap = compact ? 6 : 10;
    const int topPad = compact ? 12 : 20;
    const int botPad = compact ? 10 : 16;

    int y = topPad;
    l.actionsKickerY = y;
    y += l.kickerH + (compact ? 4 : 8);
    l.penModeY = y;
    y += l.rowH + gap;
    l.sideBtnY = y;
    y += l.rowH + (compact ? 6 : 10);
    l.divY = y;
    y += compact ? 8 : 12;
    l.styleKickerY = y;
    y += l.kickerH + (compact ? 4 : 8);
    l.hlDotsY = y;
    y += l.dotRowH;
    if (isPdf) {
        y += gap;
        l.penWidthY = y;
        y += l.rowH + gap;
        l.inkDotsY = y;
        y += l.dotRowH;
    }
    const int totalH = y + botPad;
    const int top = H() - kPanelH - totalH;
    l.bounds = {0, top, W(), totalH};
    l.actionsKickerY += top;
    l.penModeY += top;
    l.sideBtnY += top;
    l.divY += top;
    l.styleKickerY += top;
    l.hlDotsY += top;
    l.penWidthY += top;
    l.inkDotsY += top;
    return l;
}

void drawPenTopIcon(cairo_t* cr, double cx, double cy, uint8_t shade) {
    cairo_save(cr);
    gray(cr, shade);
    cairo_set_line_width(cr, 3.6);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_move_to(cr, cx - 15, cy + 15);
    cairo_line_to(cr, cx - 10, cy + 1);
    cairo_line_to(cr, cx + 10, cy - 19);
    cairo_line_to(cr, cx + 19, cy - 10);
    cairo_line_to(cr, cx - 1, cy + 10);
    cairo_close_path(cr);
    cairo_stroke(cr);
    cairo_move_to(cr, cx + 4, cy - 13);
    cairo_line_to(cr, cx + 13, cy - 4);
    cairo_stroke(cr);
    cairo_restore(cr);
}

int gMenuScaleDepth = 0;
struct MenuScaleScope {
    Metrics prev;
    bool active = false;
    explicit MenuScaleScope(double scale) : prev(metrics()), active(scale > 1.001 && gMenuScaleDepth == 0) {
        ++gMenuScaleDepth;
        if (!active) return;
        Metrics m = prev;
        m.width = static_cast<int>(std::lround(prev.width / scale));
        m.height = static_cast<int>(std::lround(prev.height / scale));
        m.scale = prev.scale * scale;
        setMetrics(m);
    }
    ~MenuScaleScope() {
        --gMenuScaleDepth;
        if (active) setMetrics(prev);
    }
};
}  // namespace

Point ReaderMenus::toMenu(Point p) const {
    if (uiScale_ <= 1.001) return p;
    return {static_cast<int>(std::lround(p.x / uiScale_)), static_cast<int>(std::lround(p.y / uiScale_))};
}

Rect ReaderMenus::toDev(Rect r) const {
    if (uiScale_ <= 1.001 || r.empty()) return r;
    const int x0 = static_cast<int>(std::floor(r.x * uiScale_));
    const int y0 = static_cast<int>(std::floor(r.y * uiScale_));
    const int x1 = static_cast<int>(std::ceil((r.x + r.w) * uiScale_));
    const int y1 = static_cast<int>(std::ceil((r.y + r.h) * uiScale_));
    return {x0, y0, std::max(0, x1 - x0), std::max(0, y1 - y0)};
}

void ReaderMenus::damageMenu(Nav& nav, Rect r, Waveform w) const { nav.damage(toDev(r), w); }

bool ReaderMenus::dragsFrom(Point at) const {
    MenuScaleScope scope(uiScale_);
    const Point p = toMenu(at);
    return !picker_ && (sliderHitRect().contains(p) || (lightOpen_ && lightSliderRect().contains(p)));
}

bool ReaderMenus::colorRowShown() { return metrics().colorPanel; }
int ReaderMenus::displayH() { return displayLayout().totalH; }
Rect ReaderMenus::displayPanelRect() { return {0, H() - kPanelH - displayH(), W(), displayH()}; }
Rect ReaderMenus::displayPanelBounds() const {
    const DisplayLayout dl = showsTextOptions() ? displayLayout() : pdfDisplayLayout();
    return {0, H() - kPanelH - dl.totalH, W(), dl.totalH};
}
Rect ReaderMenus::pdfViewRect(int i) {
    const int w = (W() - 2 * kMargin - 240) / 3;
    return {kMargin + 240 + i * w, pdfRowY(0), w - 12, pdfDisplayLayout().rowH};
}
Rect ReaderMenus::pdfContrastRect(int i) {
    const int w = (W() - 2 * kMargin - 240) / 4;
    return {kMargin + 240 + i * w, pdfRowY(1), w - 12, pdfDisplayLayout().rowH};
}
Rect ReaderMenus::contrastRect(int i) {
    const int w = (W() - 2 * kMargin - 240) / 4;
    return {kMargin + 240 + i * w, displayRowY(4), w - 12, displayLayout().rowH};
}
Rect ReaderMenus::displayContrastRect(int i) const {
    return showsTextOptions() ? contrastRect(i) : pdfContrastRect(i);
}
Rect ReaderMenus::fontRowRect() { return {kMargin, displayRowY(0), W() - 2 * kMargin, displayLayout().rowH}; }
Rect ReaderMenus::sizeMinusRect() { return {kMargin + 240, displayRowY(1), 160, displayLayout().rowH}; }
Rect ReaderMenus::sizePlusRect() { return {W() - kMargin - 160, displayRowY(1), 160, displayLayout().rowH}; }
Rect ReaderMenus::marginRect(int i) {
    const int w = (W() - 2 * kMargin - 240) / 4;
    return {kMargin + 240 + i * w, displayRowY(2), w - 12, displayLayout().rowH};
}
Rect ReaderMenus::spacingRect(int i) {
    const int w = (W() - 2 * kMargin - 240) / 3;
    return {kMargin + 240 + i * w, displayRowY(3), w - 12, displayLayout().rowH};
}
Rect ReaderMenus::orientationRect(int i) {
    const int w = (W() - 2 * kMargin - 240) / 3;
    return {kMargin + 240 + i * w, displayRowY(5), w - 12, displayLayout().rowH};
}
Rect ReaderMenus::displayOrientationRect(int i) const {
    if (showsTextOptions()) return orientationRect(i);
    const int w = (W() - 2 * kMargin - 240) / 2;
    return {kMargin + 240 + i * w, pdfRowY(2), w - 12, pdfDisplayLayout().rowH};
}
Rect ReaderMenus::colorRect(int i) {
    if (!colorRowShown()) return {};
    const int w = (W() - 2 * kMargin - 240) / 2;
    return {kMargin + 240 + i * w, displayRowY(6), w - 12, displayLayout().rowH};
}
Rect ReaderMenus::displayColorRect(int i) const {
    if (!colorRowShown()) return {};
    if (showsTextOptions()) return colorRect(i);
    const int w = (W() - 2 * kMargin - 240) / 2;
    return {kMargin + 240 + i * w, pdfRowY(3), w - 12, pdfDisplayLayout().rowH};
}

bool ReaderMenus::showsTextOptions() const { return reader_.type() != DocType::Pdf; }
bool ReaderMenus::showsPenOptions() const {
    return !reader_.preview() && !reader_.webPage() && (reader_.penSeen() || reader_.penOnKindle() || metrics().width >= 1800);
}

Rect ReaderMenus::penPanelBounds() const { return penPanelLayout(reader_.type() == DocType::Pdf).bounds; }
Rect ReaderMenus::penButtonRect(int i) const {
    const bool isPdf = reader_.type() == DocType::Pdf;
    const int n = ReaderScreen::penActionCount(isPdf);
    if (i < 0 || i >= n) return {};
    const PenPanelLayout pl = penPanelLayout(isPdf);
    const int left = pl.padX + pl.labelW + 20;
    const int w = (W() - pl.padX - left) / n;
    return {left + i * w, pl.sideBtnY, w - 12, pl.rowH};
}
Rect ReaderMenus::penHighlightDot(int i) const {
    const PenPanelLayout pl = penPanelLayout(reader_.type() == DocType::Pdf);
    const int left = pl.padX + pl.labelW + 10;
    const int cellW = (W() - pl.padX - left) / 9;
    return {left + i * cellW, pl.hlDotsY, cellW, pl.dotRowH};
}
Rect ReaderMenus::penRect(int i) const {
    const bool isPdf = reader_.type() == DocType::Pdf;
    const int n = ReaderScreen::penActionCount(isPdf);
    if (i < 0 || i >= n) return {};
    const PenPanelLayout pl = penPanelLayout(isPdf);
    const int left = pl.padX + pl.labelW + 20;
    const int w = (W() - pl.padX - left) / n;
    return {left + i * w, pl.penModeY, w - 12, pl.rowH};
}
Rect ReaderMenus::penWidthRect(int i) const {
    if (reader_.type() != DocType::Pdf) return {};
    const PenPanelLayout pl = penPanelLayout(true);
    const int left = pl.padX + pl.labelW + 20;
    const int w = (W() - pl.padX - left) / 3;
    return {left + i * w, pl.penWidthY, w - 12, pl.rowH};
}
Rect ReaderMenus::penInkDot(int i) const {
    if (reader_.type() != DocType::Pdf) return {};
    const PenPanelLayout pl = penPanelLayout(true);
    const int left = pl.padX + pl.labelW + 10;
    const int cellW = (W() - pl.padX - left) / 9;
    return {left + i * cellW, pl.inkDotsY, cellW, pl.dotRowH};
}

namespace {
std::vector<std::string> g_testFonts;
}  // namespace

void ReaderMenus::setFontsForTests(std::vector<std::string> f) { g_testFonts = std::move(f); }

const std::vector<std::string>& ReaderMenus::fonts() {
    if (!g_testFonts.empty()) return g_testFonts;
    // Scanning fonts reads every file with FreeType: once per process, not per menu.
    static const std::vector<std::string> all = [] {
        auto f = readingFonts(readingFontDirs());
        f.erase(std::remove_if(f.begin(), f.end(), isFastFont), f.end());
        const auto found = readingFonts(readingFontDirs());
        for (const char* fast : kFastFonts)  // last, Serif, Sans, Mono
            if (std::find(found.begin(), found.end(), fast) != found.end()) f.push_back(fast);
        return f;
    }();
    return all;
}

// ---- The font pop-up --------------------------------------------------------------------------

namespace {
constexpr int kPickerTitleH = 120, kPickerRowH = 100, kPickerHeadingH = 70, kPickerFooterH = 110, kPickerGap = 60;
}  // namespace

Rect ReaderMenus::fontPickerRect() const {
    // Above the bottom panel, as tall as it needs (or may) be.
    const int w = std::min(W() - 2 * kMargin, 900);
    const int maxH = H() - kPanelH - 2 * kPickerGap;
    return {(W() - w) / 2, kPickerGap, w, maxH};
}

bool ReaderMenus::headingAbove(size_t i, size_t from) {
    const auto& f = fonts();
    return isFastFont(f[i]) && (i == from || i == 0 || !isFastFont(f[i - 1]));
}

std::vector<ReaderMenus::PickerPage> ReaderMenus::pickerPages() {
    const auto& f = fonts();
    auto height = [&](size_t i, size_t from) { return kPickerRowH + (headingAbove(i, from) ? kPickerHeadingH : 0); };
    int all = 0;
    for (size_t i = 0; i < f.size(); ++i) all += height(i, 0);
    const int room = fontPickerRect().h - kPickerTitleH - (all + kPickerTitleH + 30 <= fontPickerRect().h ? 0 : kPickerFooterH);
    // The Fast group (heading and fonts) starts a page of its own if it doesn't fit where it begins
    // but would on a page.
    int fastH = 0;
    for (size_t i = 0; i < f.size(); ++i)
        if (isFastFont(f[i])) fastH += height(i, 0);
    std::vector<PickerPage> pages;
    for (size_t i = 0; i < f.size();) {
        PickerPage p{i, i};
        for (int used = 0; p.to < f.size() && (p.to == p.from || used + height(p.to, p.from) <= room); ++p.to) {
            const bool groupStarts = isFastFont(f[p.to]) && (p.to == 0 || !isFastFont(f[p.to - 1]));
            if (groupStarts && p.to > p.from && used + fastH > room && fastH <= room) break;
            used += height(p.to, p.from);
        }
        pages.push_back(p);
        i = p.to;
    }
    if (pages.empty()) pages.push_back({});
    return pages;
}

size_t ReaderMenus::pickerPage() {
    // The screen may have changed size since the page was chosen: a page that still exists.
    const size_t pages = pickerPages().size();
    if (picker_ && *picker_ >= pages) picker_ = pages - 1;
    return picker_.value_or(0);
}

Rect ReaderMenus::shownPickerRect() {
    const Rect box = fontPickerRect();
    if (pickerPages().size() > 1) return box;
    const auto rows = fontPickerRows();
    const int bottom = (rows.empty() ? box.y + kPickerTitleH : rows.back().second.y + kPickerRowH) + 30;
    return {box.x, box.y, box.w, bottom - box.y};
}

std::vector<std::pair<std::string, Rect>> ReaderMenus::fontPickerRows() {
    std::vector<std::pair<std::string, Rect>> rows;
    if (!picker_) return rows;
    const auto pages = pickerPages();
    const PickerPage p = pages[pickerPage()];
    const Rect box = fontPickerRect();
    int y = box.y + kPickerTitleH;
    for (size_t i = p.from; i < p.to; ++i) {
        if (headingAbove(i, p.from)) y += kPickerHeadingH;
        rows.push_back({fonts()[i], {box.x, y, box.w, kPickerRowH}});
        y += kPickerRowH;
    }
    return rows;
}

bool ReaderMenus::fontPickerHeadingShown() {
    if (!picker_) return false;
    const PickerPage p = pickerPages()[pickerPage()];
    for (size_t i = p.from; i < p.to; ++i)
        if (headingAbove(i, p.from)) return true;
    return false;
}

Rect ReaderMenus::fontPickerPrevRect() {
    if (!picker_ || pickerPage() == 0) return {};
    const Rect box = fontPickerRect();
    return {box.x, box.y + box.h - kPickerFooterH, box.w / 3, kPickerFooterH};
}

Rect ReaderMenus::fontPickerNextRect() {
    if (!picker_ || pickerPage() + 1 >= pickerPages().size()) return {};
    const Rect box = fontPickerRect();
    return {box.x + box.w - box.w / 3, box.y + box.h - kPickerFooterH, box.w / 3, kPickerFooterH};
}

void ReaderMenus::onPickerTap(Point p, Nav& nav) {
    std::string chosen;
    bool apply = false;
    {
        MenuScaleScope scope(uiScale_);
        const Rect box = fontPickerRect();
        pickerPage();
        if (fontPickerPrevRect().contains(p) || fontPickerNextRect().contains(p)) {
            picker_ = *picker_ + (fontPickerNextRect().contains(p) ? 1 : -1);
            damageMenu(nav, box, Waveform::Ui);
            return;
        }
        for (const auto& [font, r] : fontPickerRows())
            if (r.contains(p)) chosen = font;
        if (chosen.empty() && shownPickerRect().contains(p)) return;  // its title, padding or page number: a near miss
        picker_.reset();
        damageMenu(nav, box, Waveform::Quality);  // the page under it, without ghosts
        damageMenu(nav, displayPanelBounds(), Waveform::Ui);
        apply = !chosen.empty() && chosen != reader_.layout().font;
    }
    if (!apply) return;
    Layout l = reader_.layout();
    l.font = chosen;
    reader_.applyLayout(l, nav);
}

void ReaderMenus::drawPicker(cairo_t* cr) {
    const Rect box = fontPickerRect();
    const auto rows = fontPickerRows();
    const auto pages = pickerPages();
    const bool paged = pages.size() > 1;
    const Rect shown = shownPickerRect();  // as tall as this page's rows, or the whole box when paged
    gray(cr, 255);
    roundedRect(cr, shown.x + 1.5, shown.y + 1.5, shown.w - 3, shown.h - 3, 18);
    cairo_fill_preserve(cr);
    gray(cr, kInk);
    cairo_set_line_width(cr, 3);
    cairo_stroke(cr);
    drawText(cr, "Font", {kSans, 9, 700}, {box.x + 50, box.y + 36, box.w - 100, 60}, 1);
    const std::string current = reader_.layout().font;
    const size_t from = pickerPages()[pickerPage()].from;
    for (const auto& [font, r] : rows) {
        const auto it = std::find(fonts().begin(), fonts().end(), font);
        const size_t i = static_cast<size_t>(it - fonts().begin());
        if (headingAbove(i, from))
            drawText(cr, "FAST READING", {kSans, 6.5, 700, false, kSecondary}, {r.x + 50, r.y - kPickerHeadingH + 20, r.w - 100, 44}, 1);
        hRule(cr, r.y, r.x + 30, r.x + r.w - 30, 220);
        centredText(cr, font, {font.c_str(), 9, 400}, {r.x + 50, r.y, r.w - 180, r.h}, Align::Left);
        if (font == current) centredText(cr, "✓", {kSans, 10, 700}, {r.x + r.w - 120, r.y, 70, r.h});
    }
    if (paged) {
        const std::string where = std::to_string(pickerPage() + 1) + " / " + std::to_string(pages.size());
        const int fy = box.y + box.h - kPickerFooterH;
        centredText(cr, where, {kSans, 7.5, 400, false, kSecondary}, {box.x, fy, box.w, kPickerFooterH});
        if (!fontPickerPrevRect().empty()) centredText(cr, "‹", {kSans, 14, 400}, fontPickerPrevRect());
        if (!fontPickerNextRect().empty()) centredText(cr, "›", {kSans, 14, 400}, fontPickerNextRect());
    }
}

bool ReaderMenus::onDisplayTap(Point p, Nav& nav) {
    Layout l = reader_.layout();
    bool applyLayout = false;
    bool toggleTwoCols = false;
    std::optional<bool> setColor;
    std::optional<bool> setLandscape;
    std::optional<int> setContrast;
    bool openTrimEdit = false;
    Rect panelDev;
    {
        MenuScaleScope scope(uiScale_);
        const Rect panel = displayPanelBounds();
        if (!panel.contains(p)) return false;
        panelDev = toDev(panel);
        if (showsTextOptions()) {
            if (fontRowRect().contains(p)) {
                const auto& f = fonts();
                const auto pages = pickerPages();
                picker_ = 0;  // the page with the current font
                for (size_t i = 0; i < pages.size(); ++i)
                    for (size_t k = pages[i].from; k < pages[i].to; ++k)
                        if (f[k] == l.font) picker_ = i;
                damageMenu(nav, fontPickerRect(), Waveform::Ui);
                return true;
            }
            if (sizeMinusRect().contains(p)) {
                l.sizePt = std::max(kMinSize, l.sizePt - kSizeStep);
                applyLayout = true;
            }
            if (sizePlusRect().contains(p)) {
                l.sizePt = std::min(kMaxSize, l.sizePt + kSizeStep);
                applyLayout = true;
            }
            for (int i = 0; i < 3; ++i)
                if (spacingRect(i).contains(p)) {
                    l.lineSpacingPct = kSpacings[i];
                    applyLayout = true;
                }
            for (int i = 0; i < 4; ++i)
                if (marginRect(i).contains(p)) {
                    l.marginLevel = i;
                    applyLayout = true;
                }
        } else {
            for (int i = 0; i < 3; ++i)
                if (pdfViewRect(i).contains(p)) {
                    if (i == 1 && (l.trimMargins || !l.hasTrimBox())) {
                        openTrimEdit = true;
                    } else {
                        l.trimMargins = i == 1;
                        l.columnView = i == 2;
                        applyLayout = true;
                    }
                }
        }
        for (int i = 0; i < 4; ++i)
            if (displayContrastRect(i).contains(p)) setContrast = i;
        if (reader_.landscape() && showsTextOptions() && displayOrientationRect(2).contains(p)) toggleTwoCols = true;
        for (int i = 0; i < 2; ++i)
            if (displayColorRect(i).contains(p)) setColor = (i == 0);
        for (int i = 0; i < 2; ++i)
            if (displayOrientationRect(i).contains(p)) setLandscape = (i == 1);
    }
    if (openTrimEdit) {
        reader_.beginTrimEdit(nav);  // closes menus (destroys `this`), so return immediately
        return true;
    }
    if (setContrast) {
        if (*setContrast == l.pdfContrast) return true;
        AppSettings s = loadSettings(nav.library(), nav.device());
        s.pdfContrast = l.pdfContrast = *setContrast;
        saveSettings(nav.library(), nav.device(), s);
        reader_.applyLayout(l, nav);
        nav.damage(panelDev, Waveform::Ui);
        return true;
    }
    if (toggleTwoCols) {
        reader_.setTwoColumns(!reader_.twoColumns(), nav);
        nav.damage(panelDev, Waveform::Ui);
        return true;
    }
    if (setColor) {
        AppSettings s = loadSettings(nav.library(), nav.device());
        s.colorScreen = colorOn_ = *setColor;
        saveSettings(nav.library(), nav.device(), s);
        nav.damage(panelDev, Waveform::Ui);
        nav.setColorScreen(colorOn_);  // the app shows everything again
        return true;
    }
    if (setLandscape) {
        AppSettings s = loadSettings(nav.library(), nav.device());
        s.landscapeReading = landscape_ = *setLandscape;
        saveSettings(nav.library(), nav.device(), s);
        nav.damage(panelDev, Waveform::Ui);
        nav.orientationChanged();  // the app turns the screen (a Resize follows)
        return true;
    }
    if (applyLayout) reader_.applyLayout(l, nav);
    nav.damage(panelDev, Waveform::Ui);
    return true;
}

void ReaderMenus::drawDisplay(cairo_t* cr) {
    const Rect d = displayPanelBounds();
    fillRect(cr, d, 255);
    hRule(cr, d.y, 0, W(), 190);
    const Layout l = reader_.layout();
    const TextStyle label{kSans, 8, 500};
    if (showsTextOptions()) {
        const Rect fr = fontRowRect();
        centredText(cr, "Font", label, {kMargin, fr.y, 220, fr.h}, Align::Left);
        gray(cr, 45);
        roundedRect(cr, fr.x + 240 + 1.5, fr.y + 1.5, fr.w - 240 - 3, fr.h - 3, 14);
        cairo_set_line_width(cr, 3.5);
        cairo_stroke(cr);
        centredText(cr, l.font, {l.font.c_str(), 8.5, 400}, {fr.x + 270, fr.y, fr.w - 240 - 120, fr.h}, Align::Left);
        centredText(cr, "›", {kSans, 14, 400}, {fr.x + fr.w - 80, fr.y, 60, fr.h});
        centredText(cr, "Size", label, {kMargin, sizeMinusRect().y, 220, sizeMinusRect().h}, Align::Left);
        drawButton(cr, sizeMinusRect(), "A−", false);
        drawButton(cr, sizePlusRect(), "A+", false);
        char size[16];
        std::snprintf(size, sizeof size, "%.1f pt", l.sizePt);
        centredText(cr, size, {kSans, 8.5, 400}, {sizeMinusRect().x + 160, sizeMinusRect().y, sizePlusRect().x - sizeMinusRect().x - 160, sizeMinusRect().h});
        centredText(cr, "Spacing", label, {kMargin, spacingRect(0).y, 220, spacingRect(0).h}, Align::Left);
        for (int i = 0; i < 3; ++i)
            drawButton(cr, spacingRect(i), std::to_string(kSpacings[i]) + "%", l.lineSpacingPct == kSpacings[i]);
        centredText(cr, "Margins", label, {kMargin, marginRect(0).y, 220, marginRect(0).h}, Align::Left);
        for (int i = 0; i < 4; ++i) drawButton(cr, marginRect(i), kMarginNames[i], l.marginLevel == i);
    } else {
        centredText(cr, "View", label, {kMargin, pdfViewRect(0).y, 220, pdfViewRect(0).h}, Align::Left);
        const int view = l.columnView ? 2 : l.trimMargins ? 1 : 0;
        const char* names[] = {"Page", view == 1 ? "Trim · Edit" : "Trim", "Columns"};
        for (int i = 0; i < 3; ++i) drawButton(cr, pdfViewRect(i), names[i], view == i);
    }
    static const char* contrasts[] = {"Off", "Light", "Medium", "Dark"};
    const Rect c0 = displayContrastRect(0);
    centredText(cr, "Contrast", label, {kMargin, c0.y, 220, c0.h}, Align::Left);
    for (int i = 0; i < 4; ++i) drawButton(cr, displayContrastRect(i), contrasts[i], l.pdfContrast == i);
    const Rect o0 = displayOrientationRect(0);
    centredText(cr, "Orientation", label, {kMargin, o0.y, 220, o0.h}, Align::Left);
    for (int i = 0; i < 2; ++i) drawButton(cr, displayOrientationRect(i), i ? "Landscape" : "Portrait", landscape_ == (i == 1));
    if (reader_.landscape() && showsTextOptions()) drawButton(cr, displayOrientationRect(2), "Two columns", reader_.twoColumns());
    if (colorRowShown()) {
        const Rect col0 = displayColorRect(0);
        centredText(cr, "Color", label, {kMargin, col0.y, 220, col0.h}, Align::Left);
        for (int i = 0; i < 2; ++i) drawButton(cr, displayColorRect(i), i ? "Off" : "On", colorOn_ == (i == 0));
    }
}

bool ReaderMenus::onPenTap(Point p, Nav& nav) {
    std::optional<ReaderScreen::PenAction> setPenAct;
    std::optional<ReaderScreen::PenAction> setPenBtn;
    std::optional<int> setHlDot;
    std::optional<int> setPenWidth;
    std::optional<int> setInkDot;
    Rect panelDev;
    {
        MenuScaleScope scope(uiScale_);
        const Rect panel = penPanelBounds();
        if (!panel.contains(p)) return false;
        panelDev = toDev(panel);
        const bool isPdf = reader_.type() == DocType::Pdf;
        const int n = ReaderScreen::penActionCount(isPdf);
        for (int i = 0; i < n; ++i)
            if (penRect(i).contains(p)) setPenAct = ReaderScreen::penActionAt(isPdf, i);
        for (int i = 0; i < n; ++i)
            if (penButtonRect(i).contains(p)) setPenBtn = ReaderScreen::penActionAt(isPdf, i);
        for (int i = 0; i < 8; ++i)
            if (penHighlightDot(i).contains(p)) setHlDot = i;
        if (isPdf) {
            for (int i = 0; i < 3; ++i)
                if (penWidthRect(i).contains(p)) setPenWidth = i;
            for (int i = 0; i < 9; ++i)
                if (penInkDot(i).contains(p)) setInkDot = i;
        }
    }
    if (setPenAct) reader_.setPenAction(*setPenAct, nav);
    else if (setPenBtn) reader_.setPenButtonAction(*setPenBtn, nav);
    else if (setHlDot) reader_.choosePaletteColour(0, *setHlDot, nav);
    else if (setPenWidth) reader_.setPenWidth(*setPenWidth, nav);
    else if (setInkDot) reader_.choosePaletteColour(1, *setInkDot, nav);
    nav.damage(panelDev, Waveform::Ui);
    return true;
}

void ReaderMenus::drawPen(cairo_t* cr) {
    const bool isPdf = reader_.type() == DocType::Pdf;
    const PenPanelLayout pl = penPanelLayout(isPdf);
    fillRect(cr, pl.bounds, 255);
    hRule(cr, pl.bounds.y, 0, W(), 190);
    const TextStyle kicker{kSans, 6, 700, false, kTertiary};
    const TextStyle label{kSans, 7.8, 500};
    const bool useColor = metrics().colorPanel && colorOn_;

    auto drawDot = [&](const Rect& d, const std::string& hex, const char* name, bool chosen) {
        const double cx = d.x + d.w / 2.0;
        const double cy = d.y + pl.dotR + 12;
        if (useColor) {
            const uint32_t c = hex == "#000000" ? 0x000000u : zoteroRgb(hex);
            cairo_set_source_rgb(cr, ((c >> 16) & 255) / 255.0, ((c >> 8) & 255) / 255.0, (c & 255) / 255.0);
        } else {
            gray(cr, hex == "#000000" ? kInk : shadeOf(hex));
        }
        cairo_arc(cr, cx, cy, pl.dotR, 0, 2 * M_PI);
        cairo_fill_preserve(cr);
        gray(cr, 120);
        cairo_set_line_width(cr, 2);
        cairo_stroke(cr);
        if (chosen) {
            gray(cr, kInk);
            cairo_set_line_width(cr, 4.5);
            cairo_arc(cr, cx, cy, pl.dotR + 7, 0, 2 * M_PI);
            cairo_stroke(cr);
        }
        const int nameY = static_cast<int>(cy + pl.dotR + 10);
        const double namePt = d.w < 92 ? 4.8 : 5.2;
        centredText(cr, name, {kSans, namePt, chosen ? 700 : 400, false, kSecondary},
                    {d.x - 4, nameY, d.w + 8, std::max(24, d.y + d.h - nameY)});
    };

    // Pen actions (both PDF and EPUB).
    const int nAct = ReaderScreen::penActionCount(isPdf);
    const ReaderScreen::PenAction curPen = reader_.effectivePenAction(false);
    const ReaderScreen::PenAction curBtn = reader_.effectivePenAction(true);
    drawText(cr, "PEN ACTIONS", kicker, {pl.padX, pl.actionsKickerY, W() - 2 * pl.padX, pl.kickerH}, 1);
    centredText(cr, "Pen", label, {pl.padX, pl.penModeY, pl.labelW, pl.rowH}, Align::Left);
    for (int i = 0; i < nAct; ++i) {
        const auto a = ReaderScreen::penActionAt(isPdf, i);
        drawButton(cr, penRect(i), ReaderScreen::penActionName(a), curPen == a);
    }
    centredText(cr, "Side button", label, {pl.padX, pl.sideBtnY, pl.labelW, pl.rowH}, Align::Left);
    for (int i = 0; i < nAct; ++i) {
        const auto a = ReaderScreen::penActionAt(isPdf, i);
        drawButton(cr, penButtonRect(i), ReaderScreen::penActionName(a), curBtn == a);
    }

    // Colours & Ink.
    hRule(cr, pl.divY, pl.padX, W() - pl.padX, 220);
    drawText(cr, isPdf ? "COLOURS & INK" : "HIGHLIGHT COLOUR", kicker, {pl.padX, pl.styleKickerY, W() - 2 * pl.padX, pl.kickerH}, 1);
    centredText(cr, "Highlight", label, {pl.padX, pl.hlDotsY, pl.labelW, pl.dotRowH - 24}, Align::Left);
    for (int i = 0; i < 8; ++i) {
        const auto& c = zoteroColours()[i];
        drawDot(penHighlightDot(i), c.hex, c.name, reader_.highlightColour() == c.hex);
    }

    if (!isPdf) return;

    static const char* widths[] = {"Thin", "Medium", "Thick"};
    centredText(cr, "Ink width", label, {pl.padX, pl.penWidthY, pl.labelW, pl.rowH}, Align::Left);
    for (int i = 0; i < 3; ++i) drawButton(cr, penWidthRect(i), widths[i], reader_.penWidth() == i);
    centredText(cr, "Ink colour", label, {pl.padX, pl.inkDotsY, pl.labelW, pl.dotRowH - 24}, Align::Left);
    for (int i = 0; i < 9; ++i) {
        const std::string hex = i == 0 ? "#000000" : zoteroColours()[i - 1].hex;
        const char* name = i == 0 ? "Black" : zoteroColours()[i - 1].name;
        drawDot(penInkDot(i), hex, name, reader_.inkColour() == hex);
    }
}

void ReaderMenus::open(Nav& nav) {
    const AppSettings settings = loadSettings(nav.library(), nav.device());
    landscape_ = settings.landscapeReading;
    colorOn_ = settings.colorScreen;
    uiScale_ = nav.uiScale();
    notes_ = nav.library().annotationsFor(reader_.row().attachmentKey).size();
    MenuScaleScope scope(uiScale_);
    damageMenu(nav, topBarRect(), Waveform::Ui);
    damageMenu(nav, panelRect(), Waveform::Ui);
}

void ReaderMenus::close(Nav& nav) {
    MenuScaleScope scope(uiScale_);
    damageMenu(nav, topBarRect(), Waveform::Quality);
    damageMenu(nav, panelRect(), Waveform::Quality);
    if (lightOpen_) damageMenu(nav, lightPanelRect(), Waveform::Quality);
    if (displayOpen_) damageMenu(nav, displayPanelBounds(), Waveform::Quality);
    if (penOpen_) damageMenu(nav, penPanelBounds(), Waveform::Quality);
    if (picker_) damageMenu(nav, fontPickerRect(), Waveform::Quality);
}

void ReaderMenus::onPage(Nav& nav) {
    nav.damage(reader_.activePageArea(), Waveform::Quality);  // the page under the menus changed
}

void ReaderMenus::onSyncEvent(const SyncEvent& e, Nav& nav) {
    if (e.attachmentKey != reader_.row().attachmentKey) return;
    // The book's sync ends with its annotations, or, failing to get the file, with the download.
    const bool failed = e.kind == SyncEvent::Kind::DownloadFinished && e.error;
    if (e.kind != SyncEvent::Kind::AnnotationsReady && !failed) return;
    if (syncing_ && e.error) nav.toast(e.error->message);  // asked for: said why it didn't happen
    syncing_ = false;
    notes_ = nav.library().annotationsFor(reader_.row().attachmentKey).size();
    MenuScaleScope scope(uiScale_);
    damageMenu(nav, topBarRect(), Waveform::Ui);
    damageMenu(nav, panelRect(), Waveform::Ui);
}

int ReaderMenus::sliderPage(int x) const {
    const Rect s = sliderRect();
    const double f = std::clamp(static_cast<double>(x - s.x) / s.w, 0.0, 1.0);
    return static_cast<int>(std::lround(f * std::max(0, reader_.pageCount() - 1)));
}

void ReaderMenus::setLight(int x, Nav& nav) {
    const Rect s = lightSliderRect();
    light_ = static_cast<int>(std::lround(std::clamp(static_cast<double>(x - s.x) / s.w, 0.0, 1.0) * kMaxLight));
    if (lipc_) lipc_->set("com.lab126.powerd", "flIntensity", std::to_string(light_));
    damageMenu(nav, lightPanelRect(), Waveform::Ui);
}

void ReaderMenus::openContents(Nav& nav) {
    ReaderScreen* r = &reader_;
    auto contents = std::make_unique<ContentsScreen>(reader_.toc(), reader_.page(), [r](const TocEntry& t) { r->jumpToToc(t); });
    contents->setBookmarks(reader_.bookmarks());
    contents->setPageNumbers([r](int page) { return r->shownPage(page); });
    contents->setGoTo([r](Nav& n) {
        Nav* outer = &n;
        n.push(std::make_unique<GoToPageScreen>(r->shownPageCount(), r->shownPage(r->page()) - 1, [r, outer](int page) {
            outer->pop();  // Contents too: straight back to the book, at the page
            r->goToPage(page);
        }));
    });
    nav.push(std::move(contents));
}

void ReaderMenus::openNotes(Nav& nav) {
    ReaderScreen* r = &reader_;
    nav.push(std::make_unique<BookNotesScreen>(reader_.row(), [r](const AnnotationRecord& a) { r->jumpToAnnotation(a); }));
}

std::string ReaderMenus::pageLabel() const {
    const int shown = dragPage_ ? *dragPage_ : reader_.page();
    return reader_.type() == DocType::Pdf
               ? "Page " + std::to_string(reader_.shownPage(shown)) + " of " + std::to_string(reader_.shownPageCount())
               : "Page " + std::to_string(shown + 1) + " of " + std::to_string(reader_.pageCount());
}

void ReaderMenus::showDrag(Nav& nav) {
    // Only what moves, fast: the knob along the track (and its old place), and the page label.
    MenuScaleScope scope(uiScale_);
    const Rect s = sliderRect();
    damageMenu(nav, {s.x - 24, s.y, s.w + 48, s.h}, Waveform::Fast);
    damageMenu(nav, pageLabelRect(), Waveform::Fast);
    dragShownMs_ = nav.nowMs();
    dragBehind_ = false;
}

void ReaderMenus::onTick(Nav& nav) {
    if (!dragPage_ || !dragBehind_) return;
    if (nav.nowMs() - dragShownMs_ >= kDragFrameMs) return showDrag(nav);
    nav.wakeAt(dragShownMs_ + kDragFrameMs);
}

void ReaderMenus::onGesture(const Gesture& raw, Nav& nav) {
    Gesture g = raw;
    g.pos = toMenu(raw.pos);
    g.start = toMenu(raw.start);
    if (g.type == GestureType::DragStart) {  // the app drags at once from the slider (dragsFrom)
        if (picker_) return;
        MenuScaleScope scope(uiScale_);
        if (lightOpen_ && lightSliderRect().contains(g.start)) {
            lightDragging_ = true;
            setLight(g.pos.x, nav);
            return;
        }
        if (!sliderHitRect().contains(g.start)) return;
        dragPage_ = sliderPage(g.pos.x);
        return showDrag(nav);
    }
    if (g.type == GestureType::DragMove) {
        MenuScaleScope scope(uiScale_);
        if (lightDragging_) {
            const int prev = light_;
            const Rect s = lightSliderRect();
            const int next = static_cast<int>(std::lround(std::clamp(static_cast<double>(g.pos.x - s.x) / s.w, 0.0, 1.0) * kMaxLight));
            if (next != prev) setLight(g.pos.x, nav);
            return;
        }
        if (!dragPage_) return;
        const int page = sliderPage(g.pos.x);
        if (page == *dragPage_) return;
        dragPage_ = page;
        dragBehind_ = true;
        if (nav.nowMs() - dragShownMs_ >= kDragFrameMs) return showDrag(nav);
        nav.wakeAt(dragShownMs_ + kDragFrameMs);  // shown by onTick, unless a move comes first
        return;
    }
    if (g.type == GestureType::DragEnd) {
        int turnPage = -1;
        {
            MenuScaleScope scope(uiScale_);
            if (lightDragging_) {
                lightDragging_ = false;
                setLight(g.pos.x, nav);
                return;
            }
            if (!dragPage_) return;
            turnPage = sliderPage(g.pos.x);
            dragPage_.reset();
            dragBehind_ = false;
            const Rect s = sliderRect();
            damageMenu(nav, {s.x - 24, s.y, s.w + 48, s.h}, Waveform::Ui);  // the grays back after the fast drag
            damageMenu(nav, pageLabelRect(), Waveform::Ui);
        }
        reader_.turnTo(turnPage / reader_.viewsPerPage() * reader_.viewsPerPage());  // the page, only now
        return;
    }
    if (g.type == GestureType::Swipe && picker_) {
        MenuScaleScope scope(uiScale_);
        const size_t pages = pickerPages().size();
        const size_t cur = pickerPage();
        if ((g.dir == Direction::Left || g.dir == Direction::Up) && cur + 1 < pages) {
            picker_ = cur + 1;
            damageMenu(nav, fontPickerRect(), Waveform::Ui);
        } else if ((g.dir == Direction::Right || g.dir == Direction::Down) && cur > 0) {
            picker_ = cur - 1;
            damageMenu(nav, fontPickerRect(), Waveform::Ui);
        }
        return;
    }
    if (g.type != GestureType::Tap) return;
    if (picker_) return onPickerTap(g.pos, nav);  // over everything: a tap outside only closes it
    if (displayOpen_ && onDisplayTap(g.pos, nav)) return;
    if (penOpen_ && onPenTap(g.pos, nav)) return;

    enum class Action { None, Back, Scratch, Search, Sync, Contents, Zoom, MarkArea, AddNote, Notes, SavePreview, GoToPage, SliderTurn, Close };
    Action act = Action::None;
    int turnPage = 0;
    {
        MenuScaleScope scope(uiScale_);
        const auto frames = [&] { damageMenu(nav, cell(2).united(cell(3)), Waveform::Ui); };
        if (backRect().contains(g.pos)) act = Action::Back;
        else if (const Rect sc = scratchIconRect(); !sc.empty() && sc.contains(g.pos)) act = Action::Scratch;
        else if (showsPenOptions() && activePenIconRect().contains(g.pos)) {
            penOpen_ = !penOpen_;
            if (displayOpen_) damageMenu(nav, displayPanelBounds(), Waveform::Quality);
            if (lightOpen_) damageMenu(nav, lightPanelRect(), Waveform::Quality);
            displayOpen_ = lightOpen_ = false;
            damageMenu(nav, penPanelBounds(), penOpen_ ? Waveform::Ui : Waveform::Quality);
            damageMenu(nav, topBarRect(), Waveform::Ui);
            frames();
            return;
        } else if (activeSearchRect().contains(g.pos)) act = Action::Search;
        else if (!reader_.preview() && syncIconRect().contains(g.pos)) {
            syncing_ = true;
            damageMenu(nav, topBarRect(), Waveform::Ui);
            act = Action::Sync;
        } else if (contentsIconRect().contains(g.pos) || cell(0).contains(g.pos)) act = Action::Contents;
        else if (cell(4).contains(g.pos)) act = Action::Zoom;
        else if (cell(5).contains(g.pos)) act = Action::MarkArea;
        else if (cell(6).contains(g.pos)) act = Action::AddNote;
        else if (cell(1).contains(g.pos)) act = Action::Notes;
        else if (cell(2).contains(g.pos)) {
            displayOpen_ = !displayOpen_;
            if (lightOpen_) damageMenu(nav, lightPanelRect(), Waveform::Quality);
            if (penOpen_) {
                damageMenu(nav, penPanelBounds(), Waveform::Quality);
                damageMenu(nav, topBarRect(), Waveform::Ui);
            }
            lightOpen_ = penOpen_ = false;
            damageMenu(nav, displayPanelBounds(), displayOpen_ ? Waveform::Ui : Waveform::Quality);
            frames();
            return;
        } else if (cell(3).contains(g.pos)) {
            lightOpen_ = !lightOpen_;
            if (displayOpen_) damageMenu(nav, displayPanelBounds(), Waveform::Quality);
            if (penOpen_) {
                damageMenu(nav, penPanelBounds(), Waveform::Quality);
                damageMenu(nav, topBarRect(), Waveform::Ui);
            }
            displayOpen_ = penOpen_ = false;
            if (lightOpen_ && lipc_) {
                const std::string v = lipc_->get("com.lab126.powerd", "flIntensity");
                light_ = v.empty() ? -1 : std::atoi(v.c_str());
            }
            damageMenu(nav, lightPanelRect(), lightOpen_ ? Waveform::Ui : Waveform::Quality);
            frames();
            return;
        } else if (cell(7).contains(g.pos)) act = Action::SavePreview;
        else if (lightOpen_ && lightPanelRect().contains(g.pos)) {
            setLight(g.pos.x, nav);
            return;
        } else if (reader_.shownPageCount() > 1 && pageLabelRect().contains(g.pos)) {
            act = Action::GoToPage;
        } else if (sliderHitRect().contains(g.pos)) {
            turnPage = sliderPage(g.pos.x);
            act = Action::SliderTurn;
        } else if (!topBarRect().contains(g.pos) && !panelRect().contains(g.pos) &&
                   !(displayOpen_ && displayPanelBounds().contains(g.pos)) &&
                   !(penOpen_ && penPanelBounds().contains(g.pos))) {
            act = Action::Close;
        }
    }
    switch (act) {
        case Action::None: return;
        case Action::Back:
            reader_.flushInk(nav);  // handwriting becomes annotations first, so the sync sends them
            if (reader_.preview()) {
                reader_.requestPreviewClose(nav);
                return;
            }
            if (loadSettings(nav.library(), nav.device()).syncIntervalMinutes == 0) nav.sync().pushSoon();
            else nav.sync().syncNow();
            nav.pop();
            return;
        case Action::Scratch:
            return reader_.openScratch(nav);  // closes menus and opens the Scratchpad drawer
        case Action::Search:
            nav.push(std::make_unique<BookSearchScreen>(reader_));
            return;
        case Action::Sync:
            nav.sync().openBook(reader_.row().key, reader_.row().attachmentKey);
            return;
        case Action::Contents: return openContents(nav);
        case Action::Zoom:
            if (reader_.isZoomed()) {
                ReaderScreen& r = reader_;  // closeMenus destroys this ReaderMenus
                r.closeMenus(nav);
                r.resetZoom(nav);
                return;
            }
            return reader_.zoomArea(nav);  // closes us
        case Action::MarkArea: return reader_.markArea(nav);  // closes us
        case Action::AddNote: return reader_.addNote(nav);    // closes us
        case Action::Notes: return openNotes(nav);
        case Action::SavePreview:
            reader_.savePreviewAndClose(nav);
            return;
        case Action::GoToPage:
            reader_.openGoToPage(nav);
            return;
        case Action::SliderTurn:
            reader_.turnTo(turnPage / reader_.viewsPerPage() * reader_.viewsPerPage());  // a page's start
            return;
        case Action::Close:
            reader_.closeMenus(nav);
            return;
    }
}

void ReaderMenus::draw(Canvas& canvas) {
    cairo_t* cr = canvas.cr();
    cairo_save(cr);
    if (uiScale_ > 1.001) cairo_scale(cr, uiScale_, uiScale_);
    MenuScaleScope scope(uiScale_);
    // Top bar.
    const Rect top = topBarRect();
    fillRect(cr, top, 255);
    hRule(cr, top.y + top.h - 2, 0, W(), 190);
    gray(cr, kInk);
    cairo_set_line_width(cr, 6);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_move_to(cr, kMargin + 22, 52);
    cairo_line_to(cr, kMargin, 74);
    cairo_line_to(cr, kMargin + 22, 96);
    cairo_stroke(cr);
    centredText(cr, reader_.preview() ? "Back" : "Library", {kSans, 8.5, 500}, {kMargin + 44, 30, 220, 90}, Align::Left);
    const std::string title = reader_.row().title.empty() ? "Untitled" : reader_.row().title;
    const Rect sr = activeSearchRect();
    int rightIconX = sr.x;
    if (showsPenOptions()) rightIconX = std::min(rightIconX, activePenIconRect().x);
    if (const Rect sc = scratchIconRect(); !sc.empty()) rightIconX = std::min(rightIconX, sc.x);
    const int titleRight = rightIconX - 24;
    if (reader_.preview()) {  // the title, and a quiet "Preview" badge: it isn't in the library
        const Rect room{320, 30, std::max(0, titleRight - 320), 90};
        const TextStyle badge{kSans, 6, 700};
        const int bw = measureText("Preview", badge, std::max(1, room.w), 1).width + 36;
        const int maxTitleW = std::max(0, room.w - bw - 20);
        const int tw = maxTitleW > 0 ? std::min(maxTitleW, measureText(title, {kSerif, 9, 700}, maxTitleW, 1).width) : 0;
        const int x = room.x + std::max(0, (room.w - tw - (tw > 0 ? 20 : 0) - bw) / 2);
        if (tw > 0) centredText(cr, title, {kSerif, 9, 700}, {x, room.y, tw, room.h}, Align::Left);
        const Rect b{x + tw + (tw > 0 ? 20 : 0), room.y + (room.h - 50) / 2, std::min(bw, room.w), 50};
        fillRect(cr, b, 235);
        centredText(cr, "Preview", badge, {b.x + 18, b.y, std::max(0, b.w - 36), b.h});
    } else {
        centredText(cr, title, {kSerif, 9, 700}, {320, 30, std::max(0, titleRight - 320), 90});
    }
    if (const Rect sc = scratchIconRect(); !sc.empty()) {
        // Notepad/scratchpad icon: crisp rounded sheet with two faint ruled lines and pencil corner.
        const double cx = sc.x + sc.w / 2.0, cy = sc.y + sc.h / 2.0;
        cairo_save(cr);
        gray(cr, kInk);
        cairo_set_line_width(cr, 4.5);
        cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
        cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
        roundedRect(cr, cx - 18, cy - 22, 36, 44, 5);
        cairo_stroke(cr);
        cairo_set_line_width(cr, 3.5);
        cairo_move_to(cr, cx - 9, cy - 8);
        cairo_line_to(cr, cx + 9, cy - 8);
        cairo_move_to(cr, cx - 9, cy + 4);
        cairo_line_to(cr, cx + 9, cy + 4);
        cairo_move_to(cr, cx - 9, cy + 15);
        cairo_line_to(cr, cx + 2, cy + 15);
        cairo_stroke(cr);
        cairo_restore(cr);
    }
    if (showsPenOptions()) {
        const Rect pr = activePenIconRect();
        if (penOpen_) {
            gray(cr, kInk);
            cairo_set_line_width(cr, 3);
            roundedRect(cr, pr.x + 6, pr.y + 6, pr.w - 12, pr.h - 12, 14);
            cairo_stroke(cr);
        }
        drawPenTopIcon(cr, pr.x + pr.w / 2.0, pr.y + pr.h / 2.0, kInk);
    }
    searchIcon(cr, sr.x + sr.w / 2.0 - 4, sr.y + sr.h / 2.0 - 4, kInk);
    if (!reader_.preview()) {
        const Rect sy = syncIconRect();
        if (syncing_) {
            gray(cr, kSecondary);
            cairo_set_line_width(cr, 2.5);
            roundedRect(cr, sy.x + 6, sy.y + 6, sy.w - 12, sy.h - 12, 14);
            cairo_stroke(cr);
        }
        syncIcon(cr, sy.x + sy.w / 2.0, sy.y + sy.h / 2.0, syncing_ ? kSecondary : kInk);
    }
    const Rect ci = contentsIconRect();
    for (int i = 0; i < 3; ++i) fillRect(cr, {ci.x + 18, ci.y + 22 + i * 16, ci.w - 36, 5}, kInk);

    // Light panel (above the bottom panel).
    if (lightOpen_) {
        const Rect lp = lightPanelRect();
        fillRect(cr, lp, 255);
        hRule(cr, lp.y, 0, W(), 190);
        centredText(cr, "Light", {kSans, 8, 500}, {kMargin, lp.y + 40, 110, 90}, Align::Left);
        const Rect ls = lightSliderRect();
        const double f = light_ < 0 ? 0 : static_cast<double>(light_) / kMaxLight;
        progressBar(cr, {ls.x, ls.y + ls.h / 2 - 6, ls.w, 12}, f);
        centredText(cr, light_ < 0 ? "–" : std::to_string(light_), {kSans, 8, 400, false, kSecondary},
                    {ls.x + ls.w + 20, lp.y + 40, 100, 90}, Align::Left);
    }

    if (displayOpen_) drawDisplay(cr);
    if (penOpen_) drawPen(cr);

    // Bottom panel.
    const Rect p = panelRect();
    fillRect(cr, p, 255);
    hRule(cr, p.y, 0, W(), 190);
    const int shown = dragPage_ ? *dragPage_ : reader_.page();
    const std::string where = pageLabel();
    drawText(cr, reader_.chapter(), {kSans, 8, 500}, {kMargin, p.y + 28, W() - 2 * kMargin - 380, 50}, 1);
    drawText(cr, where, {kSans, 7.5, 400, false, kSecondary}, pageLabelRect(), 1, Align::Right);
    const Rect s = sliderRect();
    const double f = reader_.pageCount() > 1 ? static_cast<double>(shown) / (reader_.pageCount() - 1) : 0;
    progressBar(cr, {s.x, s.y + s.h / 2 - 6, s.w, 12}, f);
    gray(cr, kInk);
    cairo_arc(cr, s.x + f * s.w, s.y + s.h / 2.0, 18, 0, 2 * M_PI);
    cairo_fill(cr);
    using Icon = void (*)(cairo_t*, double, double, uint8_t);
    const Icon icons[] = {contentsIcon, notesIcon, displayIcon, lightIcon, zoomAreaIcon, areaIcon, stickyNoteIcon, saveIcon};
    const auto kinds = buttonKinds();
    const int n = static_cast<int>(kinds.size());
    for (int slot = 0; slot < n; ++slot) {
        const int i = kinds[static_cast<size_t>(slot)];
        std::string label = kButtons[i];
        if (i == 1) label = notesLabel();
        if (i == 4 && reader_.isZoomed()) label = "Full page";
        if (i == 7 && !reader_.previewAnnotations().empty())
            label = "Save (" + std::to_string(reader_.previewAnnotations().size()) + ")";
        const Rect r = buttonRect(slot, n);
        if ((i == 3 && lightOpen_) || (i == 2 && displayOpen_)) {  // open: outlined, as a chosen tab
            gray(cr, kInk);
            cairo_set_line_width(cr, 3);
            roundedRect(cr, r.x + 1.5, r.y + 1.5, r.w - 3, r.h - 3, 14);
            cairo_stroke(cr);
        }
        icons[i](cr, r.x + r.w / 2.0, r.y + 48, kInk);
        centredText(cr, label, labelStyle(label, r.w - 8), {r.x + 4, r.y + 84, r.w - 8, 40});
    }
    if (picker_) drawPicker(cr);
    cairo_restore(cr);
}

TextStyle ReaderMenus::labelStyle(const std::string& label, int room) {
    // A long label (Notes (128) on the KT4, seven cells to a row) a little smaller, as needed.
    TextStyle st{kSans, 6.5, 500};
    while (st.size_pt > 5.5 && measureText(label, st, 10000, 1).width > room) st.size_pt -= 0.5;
    return st;
}

}  // namespace zk
