#include "app.hpp"
#include <algorithm>
#include <cmath>

namespace qc {
// 图片从复制瞬间开始计时，清空或关闭记录后丢弃仍在编码的旧结果。
void App::captureImage(QrImage source, std::wstring app, Id copiedMs, ULONGLONG tick) {
    if (!imageWorker_) imageWorker_ = std::make_unique<ImageWorker>();
    auto size = source.bytes.size();
    auto generation = imageGeneration_;
    imageWorker_->post(size, [this, source = std::move(source), app = std::move(app), copiedMs, tick, generation] {
        try {
            auto image = prepareImage(source);
            image->source = app; image->copiedMs = copiedMs; image->tick = tick;
            complete(window_, [this, generation, image] {
                if (generation != imageGeneration_ || !images_.add(image, settings_, GetTickCount64())) return;
                updateImages();
            });
        } catch (const std::exception&) {
            // 被动监听时静默跳过损坏或不受支持的图片，避免干扰前台应用。
        }
    });
}

// 在定时器两次触发之间也检查期限，过期的图片不能继续复制或预览。
std::shared_ptr<const HistoryImage> App::liveImage(Id id) const {
    auto image = images_.find(id);
    if (!image || !settings_.imageHistory || GetTickCount64() - image->tick >= settings_.imageMinutes * 60000ull) return {};
    return image;
}

// 图片变化不重查数据库，用户翻到较早历史时保持选中项和滚动位置。
void App::updateImages() {
    scheduleImages();
    if (pendingImageId_ && !liveImage(pendingImageId_)) cancelImageCopy();
    if (!historyPage() || !IsWindowVisible(window_) || loading_ || searchPending_) return;
    Id selected = selected_ < static_cast<int>(items_.size()) ? items_[selected_].id : 0;
    int first = 0;
    while (first + 1 < static_cast<int>(rows_.size()) && rows_[first + 1].first <= scroll_) ++first;
    Id anchor = scroll_ && first < static_cast<int>(items_.size()) && first < static_cast<int>(rows_.size()) ? items_[first].id : 0;
    int offset = anchor ? scroll_ - rows_[first].first : 0;
    images_.merge(items_, windowText(search_), more_);
    updateListMetrics();
    bool keepSelection = selected_ || scroll_;
    bool previewPresent = false;
    for (int i = 0; i < static_cast<int>(items_.size()); ++i) {
        if (keepSelection && items_[i].id == selected) selected_ = i;
        if (items_[i].id == anchor) setScroll(rows_[i].first + offset);
        if (items_[i].id == preview_.id) previewPresent = true;
    }
    if (!previewPresent) closePreview();
    selected_ = std::clamp(selected_, 0, std::max(0, static_cast<int>(items_.size()) - 1));
    InvalidateRect(list_, nullptr, FALSE);
}

// 只在倒计时需要变化或缓存到期时触发定时器。
void App::scheduleImages() {
    KillTimer(window_, ImageTimer);
    auto delay = images_.nextChange(settings_, GetTickCount64(), historyPage() && IsWindowVisible(window_));
    if (delay) SetTimer(window_, ImageTimer, delay, nullptr);
}

// 隐藏主窗口后仍定时释放图像，最后一分钟显示剩余秒数。
void App::expireImages() {
    if (images_.prune(settings_, GetTickCount64())) updateImages();
    else {
        scheduleImages();
        if (historyPage() && IsWindowVisible(window_)) InvalidateRect(list_, nullptr, FALSE);
    }
}

void App::cancelImageCopy() {
    ++imageCopyRevision_;
    pendingImageId_ = 0;
    pendingImage_.reset();
}

// 后台准备原图，期间若窗口、目标操作或剪贴板发生变化则取消自动写入。
void App::copyImage(Id id, bool paste) {
    auto image = liveImage(id);
    if (!image) { notice(L"图片已过期"); return; }
    cancelImageCopy(); cancelTextWork();
    auto revision = imageCopyRevision_;
    imageClipboardSequence_ = GetClipboardSequenceNumber();
    pendingImageId_ = id;
    if (!imageWorker_->post(0, [this, image, revision, paste] {
        try {
            auto data = std::make_shared<ImageTransfer>(*image, decodePng(image->png));
            complete(window_, [this, data, revision, paste] {
                if (imageCopyRevision_ != revision) return;
                if (pendingCopy_) { wipe(*pendingCopy_); pendingCopy_.reset(); }
                pendingImage_ = data; pendingSensitive_ = false; pendingPaste_ = paste;
                copyRetries_ = 0; finishCopy();
            });
        } catch (const std::exception& e) {
            auto message = errorText(e);
            complete(window_, [this, revision, message = std::move(message)] {
                if (revision == imageCopyRevision_) { cancelImageCopy(); error(message); }
            });
        }
    })) { cancelImageCopy(); notice(L"图片处理繁忙，请稍后重试。"); }
}

// 按图片编号执行操作，避免菜单打开期间历史重排导致选错图片。
void App::imageMenu(Id id, POINT point) {
    auto menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, 1, L"复制图片");
    AppendMenuW(menu, MF_STRING, 2, L"另存为 PNG…");
    AppendMenuW(menu, MF_STRING, 3, L"识别二维码");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, 4, L"删除");
    inMenu_ = true;
    auto choice = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, point.x, point.y, 0, window_, nullptr);
    inMenu_ = false; DestroyMenu(menu);
    if (!choice) return;
    if (choice == 1) { copyImage(id, false); return; }
    if (choice == 4) { images_.remove(id); updateImages(); return; }
    if (choice == 2) {
        inMenu_ = true;
        try {
            auto path = choosePngPath(qrFileName(L""), L"保存剪贴板图片");
            inMenu_ = false;
            if (path.empty()) return;
            auto image = liveImage(id);
            if (!image) { notice(L"图片已过期，未保存"); return; }
            saveImagePng(*image, path); notice(L"图片已保存");
        } catch (...) { inMenu_ = false; throw; }
    } else if (choice == 3) {
        auto image = liveImage(id);
        if (!image) { notice(L"图片已过期"); return; }
        switchTab(2); switchQrMode(false);
        scanQrImage({{}, image->png, false});
    }
}

// 列表使用缩略图，浮窗使用原图，二者均按给定区域等比绘制。
void App::drawPixels(HDC dc, const Pixels& image, RECT rect) {
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = image.width;
    info.bmiHeader.biHeight = -image.height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    int mode = SetStretchBltMode(dc, HALFTONE);
    SetBrushOrgEx(dc, 0, 0, nullptr);
    StretchDIBits(dc, rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top,
        0, 0, image.width, image.height, image.data.data(), &info, DIB_RGB_COLORS, SRCCOPY);
    SetStretchBltMode(dc, mode);
}

// 缩略图预留固定宽度，竖图和长截图不改变卡片高度。
void App::paintHistoryImage(HDC dc, const Item& item, int top, int width, const std::wstring& meta) {
    auto image = liveImage(item.id);
    if (!image) return;
    auto& thumb = image->thumbnail;
    RECT frame{px(30), px(top + 11), px(150), px(top + 89)};
    FillRect(dc, &frame, background_);
    double scale = std::min(double(px(120)) / thumb.width, double(px(78)) / thumb.height);
    int w = std::max(1, int(thumb.width * scale)), h = std::max(1, int(thumb.height * scale));
    int x = px(90) - w / 2, y = px(top + 50) - h / 2;
    RECT bounds{x, y, x + w, y + h};
    if (multiSelecting()) {
        // 仅淡化卡片缩略图，原图和缓存始终保留原色。
        auto faded = thumb;
        for (size_t i = 0; i < faded.data.size(); i += 4) {
            auto pixel = faded.data.data() + i;
            int gray = (pixel[0] + pixel[1] + pixel[2]) / 3;
            pixel[0] = pixel[1] = pixel[2] = static_cast<BYTE>((gray + 2 * GetRValue(card_)) / 3);
        }
        drawPixels(dc, faded, bounds);
    } else drawPixels(dc, thumb, bounds);
    auto left = static_cast<Id>(image->tick + settings_.imageMinutes * 60000ull) - static_cast<Id>(GetTickCount64());
    auto ttl = left > 60000 ? std::to_wstring((left + 59999) / 60000) + L" 分钟" : std::to_wstring(std::max<Id>(1, (left + 999) / 1000)) + L" 秒";
    text(dc, item.title, {px(165), px(top + 12), px(width - 30), px(top + 36)}, bold_, multiSelecting() ? muted_ : ink_);
    text(dc, L"剩余 " + ttl, {px(165), px(top + 40), px(width - 30), px(top + 60)}, small_, multiSelecting() ? muted_ : accent_);
    text(dc, meta, {px(165), px(top + 65), px(width - 30), px(top + 87)}, small_, muted_);
}
}
