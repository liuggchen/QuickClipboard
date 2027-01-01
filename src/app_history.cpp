#include "app.hpp"
#include <algorithm>
#include <utility>

namespace qc {
namespace {
constexpr int TextHeight = 64, TextLineHeight = 20, ImageHeight = 100, HistoryGap = 8;
constexpr const wchar_t* JoinLabels[] = {L"换行", L"英文逗号", L"中文逗号", L"空格", L"无分隔符", L"SQL IN", L"自定义"};
static_assert(std::size(JoinLabels) == static_cast<size_t>(JoinMode::Custom) + 1);
}

// 退出或改选时撤销尚未完成的处理，包含因剪贴板占用而延迟的写入。
void App::cancelTextWork() {
    ++textRevision_;
    if (!pendingCopy_) return;
    KillTimer(window_, CopyTimer);
    wipe(*pendingCopy_); pendingCopy_.reset();
    afterTextCopy_ = {};
}

// 恢复普通历史页，取消仍未松开的点击，避免退出多选后误粘贴。
void App::endSelection() {
    pressedHistory_ = 0;
    cancelTextWork();
    closePreview();
    choices_.clear();
    layout();
    SetFocus(search_);
}

// 按点击顺序保存快照。窗口只读编号，全文读取和合并在同一个串行工作线程完成。
void App::toggleChoice(int index) {
    if (!historyPage() || saving_ || loading_ || searchPending_ || index < 0 || index >= static_cast<int>(items_.size())) return;
    const auto& item = items_[index];
    if (item.image) return;
    closePreview(); cancelImageCopy(); cancelTextWork();
    selected_ = index;
    bool first = choices_.empty();
    auto it = std::find_if(choices_.begin(), choices_.end(), [&](const TextChoice& c) { return c.id == item.id; });
    if (it != choices_.end()) {
        choices_.erase(it);
        if (choices_.empty()) { endSelection(); return; }
    } else {
        auto value = std::make_shared<std::wstring>();
        choices_.push_back({item.id, value});
        worker_->post([this, id = item.id, value](Database& db) {
            try { *value = db.historyText(id); }
            catch (const std::exception& e) {
                auto message = errorText(e);
                complete(window_, [this, value, message = std::move(message)] {
                    if (!std::erase_if(choices_, [&](const TextChoice& c) { return c.value == value; })) return;
                    cancelTextWork();
                    if (choices_.empty()) endSelection(); else redraw();
                    error(message);
                });
            }
        });
    }
    status_.clear();
    if (first) {
        joinMode_ = lastJoin_.mode;
        SetWindowTextW(joinCustom_, lastJoin_.custom.c_str());
        updateJoinButton();
        layout();
    } else redraw();
    ensureVisible(index);
    SetFocus(search_);
}

// 按卡片正文的实际可用宽度排版，缓存前两行的原文区间，返回列表内容底部坐标。
int App::measureHistory(int width) {
    historyLayouts_.clear();
    historyLayouts_.reserve(items_.size());
    auto dc = GetDC(list_);
    auto old = SelectObject(dc, font_);
    int y = 4;
    for (const auto& item : items_) {
        int height = ImageHeight;
        auto& layout = historyLayouts_.emplace_back();
        if (!item.image) {
            // 单独的行尾换行不占第二行，复制和全文预览仍使用原文。
            std::wstring_view title = item.title;
            while (title.ends_with(L'\r') || title.ends_with(L'\n')) title.remove_suffix(1);
            layout = wrapFieldText(dc, title, width, 2);
            layout.truncated = layout.truncated || item.truncated;
            height = TextHeight + (layout.lines.size() > 1 ? TextLineHeight : 0);
        }
        if (!rows_.empty()) y += HistoryGap;
        rows_.emplace_back(y, height);
        y += height;
    }
    SelectObject(dc, old); ReleaseDC(list_, dc);
    // 末张卡片只保留列表底部留白，避免刚好放得下时多出滚动条。
    return more_ ? y + HistoryGap : y;
}

// 正文最多两行，时间、来源和多选编号始终与卡片底边对齐。
void App::paintHistoryText(HDC dc, size_t index, RECT row, const std::wstring& meta, size_t order) {
    const auto& layout = historyLayouts_[index];
    std::wstring_view title = items_[index].title;
    for (size_t i = 0; i < layout.lines.size(); ++i) {
        auto [offset, count] = layout.lines[i];
        auto line = title.substr(offset, count);
        int top = row.top + px(10 + static_cast<int>(i) * TextLineHeight);
        RECT bounds{row.left, top, row.right, top + px(TextLineHeight)};
        if (layout.truncated && i + 1 == layout.lines.size())
            text(dc, std::wstring(line) + L"…", bounds, font_, ink_);
        else text(dc, line, bounds, font_, ink_);
    }
    RECT info{row.left, row.bottom - px(31), row.right, row.bottom - px(9)};
    if (order) drawChoice(dc, info, order);
    text(dc, meta, info, small_, muted_);
}

// 在来源行右侧绘制序号，并为来源文字留出剩余空间。
void App::drawChoice(HDC dc, RECT& info, size_t order) {
    auto value = std::to_wstring(order);
    int width = px(22 + std::max(0, static_cast<int>(value.size()) - 2) * 7);
    RECT badge{info.right - width, info.top, info.right, info.bottom};
    info.right = badge.left - px(8);
    auto fill = CreateSolidBrush(accent_);
    auto old = SelectObject(dc, fill); auto pen = SelectObject(dc, GetStockObject(NULL_PEN));
    RoundRect(dc, badge.left, badge.top, badge.right, badge.bottom, px(22), px(22));
    SelectObject(dc, pen); SelectObject(dc, old); DeleteObject(fill);
    text(dc, value, badge, small_, accentInk_, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
}

// 空的自定义输入不参与合并，直接拼接可选择「无分隔符」。
void App::updateJoinButton() {
    auto label = std::wstring(JoinLabels[static_cast<size_t>(joinMode_)]) + L"  ▾";
    SetWindowTextW(joinStyle_, label.c_str());
    EnableWindow(joinCopy_, joinMode_ != JoinMode::Custom || GetWindowTextLengthW(joinCustom_) > 0);
}

// 自定义分隔符直接在底栏编辑，空格等原样保留。
void App::chooseSeparator() {
    if (!multiSelecting()) return;
    closePreview();
    auto menu = CreatePopupMenu();
    for (size_t i = 0; i < std::size(JoinLabels); ++i) {
        bool checked = i == static_cast<size_t>(joinMode_);
        AppendMenuW(menu, MF_STRING | (checked ? MF_CHECKED : 0), 1 + i, JoinLabels[i]);
    }
    RECT button{}; GetWindowRect(joinStyle_, &button);
    inMenu_ = true;
    int choice = TrackPopupMenu(menu, TPM_BOTTOMALIGN | TPM_RETURNCMD | TPM_RIGHTBUTTON, button.left, button.top, 0, window_, nullptr);
    inMenu_ = false; DestroyMenu(menu);
    if (!choice || !multiSelecting()) return;
    cancelTextWork();
    joinMode_ = static_cast<JoinMode>(choice - 1);
    updateJoinButton(); layout();
    if (joinMode_ == JoinMode::Custom) {
        SetFocus(joinCustom_); SendMessageW(joinCustom_, EM_SETSEL, 0, -1);
    } else SetFocus(search_);
}

// 即使选择跨页、跨搜索，始终按选择时的完整内容合并；写入成功后才退出多选。
void App::mergeSelection() {
    if (!multiSelecting()) return;
    JoinOptions options{joinMode_, joinMode_ == JoinMode::Custom ? windowText(joinCustom_) : lastJoin_.custom};
    if (options.mode == JoinMode::Custom && options.custom.empty()) { SetFocus(joinCustom_); return; }
    closePreview(); cancelTextWork();
    worker_->post([this, revision = textRevision_, choices = choices_, options = std::move(options)](Database&) {
        std::vector<std::wstring_view> values;
        values.reserve(choices.size());
        for (const auto& choice : choices) {
            if (choice.value->empty()) return;
            values.emplace_back(*choice.value);
        }
        auto value = joinTexts(values, options);
        complete(window_, [this, revision, value = std::move(value), count = choices.size(), options]() mutable {
            if (revision != textRevision_) return;
            copy(std::move(value), false, false, [this, count, options] {
                lastJoin_ = options;
                endSelection();
                notice(L"已合并复制 " + std::to_wstring(count) + L" 条文本");
                worker_->post([options](Database& db) { db.saveJoinOptions(options); });
            });
        });
    });
}

// 读取完整文本后再检查操作是否仍有效，防止用户已进入多选时触发先前的单条粘贴。
void App::copyHistoryText(Id id, bool paste) {
    cancelImageCopy(); cancelTextWork();
    worker_->post([this, id, paste, revision = textRevision_](Database& db) {
        auto value = db.historyText(id);
        complete(window_, [this, paste, revision, value = std::move(value)]() mutable {
            if (revision == textRevision_) copy(std::move(value), false, paste);
        });
    });
}

// 右键操作只复制处理后的完整文本，处理结果为空时保留当前剪贴板。
void App::processHistory(Id id, TextAction action) {
    cancelImageCopy(); cancelTextWork();
    worker_->post([this, id, action, revision = textRevision_](Database& db) {
        auto result = processText(db.historyText(id), action);
        complete(window_, [this, revision, action, result = std::move(result)]() mutable {
            if (revision != textRevision_) return;
            if (result.value.empty()) { notice(L"处理结果为空，剪贴板未改变"); return; }
            std::wstring message;
            switch (action) {
            case TextAction::Trim: message = L"已 Trim 并复制"; break;
            case TextAction::TrimLower: message = L"已 Trim、转小写并复制"; break;
            case TextAction::RemoveBlank: message = L"已复制，去除 " + std::to_wstring(result.removed) + L" 个空行"; break;
            case TextAction::UniqueLines: message = L"已复制，去除 " + std::to_wstring(result.removed) + L" 个重复行"; break;
            }
            copy(std::move(result.value), false, false, [this, message] { notice(message); });
        });
    });
}
}
