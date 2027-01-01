#include "app.hpp"
#include <windowsx.h>
#include <richedit.h>
#include <algorithm>
#include <cmath>

namespace qc {
// 复用当前可视宽度下的排版结果，仅在文字未完整展示时弹出全文。
bool App::canPreview(int index) const {
    if (index < 0 || index >= static_cast<int>(items_.size())) return false;
    if (items_[index].image) return !multiSelecting();
    return index < static_cast<int>(historyLayouts_.size()) && historyLayouts_[index].truncated;
}

// 只在进入另一条卡片时重新计时，卡片内部的小幅移动不影响预览。
void App::hoverHistory(int index) {
    if (!settings_.hoverPreview || searchPending_ || loading_ || inMenu_ || saving_ || GetCapture() ||
        index < 0 || index >= static_cast<int>(items_.size())) return;
    if (preview_.id == items_[index].id) { preview_.left = 0; return; }
    POINT cursor{};
    if (GetCursorPos(&cursor) && cursor.x == previewClosedAt_.x && cursor.y == previewClosedAt_.y) return;
    closePreview();
    if (!canPreview(index)) return;
    preview_.id = items_[index].id;
    preview_.start = GetTickCount64();
    SetTimer(window_, PreviewTimer, 40, nullptr);
}

// 使尚未返回的查询失效，并及时释放全文控件和解码后的大图。
void App::closePreview() {
    if (!preview_.id) return;
    // 关闭浮窗会触发新的鼠标消息，图片到期后也要等用户移动再展示下一条。
    GetCursorPos(&previewClosedAt_);
    ++previewRevision_;
    KillTimer(window_, PreviewTimer);
    auto popup = preview_.window;
    bool restore = popup && (GetFocus() == preview_.edit || GetForegroundWindow() == popup);
    preview_.id = 0;
    if (popup && IsWindow(popup)) DestroyWindow(popup);
    if (preview_.font) DeleteObject(preview_.font);
    preview_ = {};
    if (restore && GetForegroundWindow() == window_ && IsWindowEnabled(search_)) SetFocus(search_);
}

// 允许鼠标跨过窗口间隙。异步返回时再次检查指针和条目，防止显示上一次的结果。
void App::previewTick() {
    if (!preview_.id) return;
    if (preview_.menu) return;
    auto foreground = GetForegroundWindow();
    if (!historyPage() || !IsWindowVisible(window_) || (foreground != window_ && (!preview_.window || foreground != preview_.window))) {
        closePreview(); return;
    }
    POINT cursor{}; GetCursorPos(&cursor);
    auto under = WindowFromPoint(cursor);
    auto popup = preview_.window;
    if (popup && (under == popup || IsChild(popup, under) || GetCapture() == popup || (preview_.edit && GetCapture() == preview_.edit))) {
        preview_.left = 0; return;
    }
    auto pos = std::find_if(items_.begin(), items_.end(), [this](const Item& item) { return item.id == preview_.id; });
    auto index = static_cast<size_t>(pos - items_.begin());
    if (pos == items_.end() || index >= rows_.size()) { closePreview(); return; }
    auto [top, height] = rows_[index];
    RECT row{}; GetClientRect(list_, &row);
    row.left = px(18); row.right -= px(18);
    row.top = px(top - scroll_); row.bottom = px(top - scroll_ + height);
    MapWindowPoints(list_, nullptr, reinterpret_cast<POINT*>(&row), 2);
    auto tick = GetTickCount64();
    if (under != list_ || !PtInRect(&row, cursor)) {
        if (!preview_.left) preview_.left = tick;
        if (!popup || tick - preview_.left >= 200) closePreview();
        return;
    }
    preview_.left = 0;
    if (popup || tick - preview_.start < 400) return;
    if (!preview_.value.empty() || preview_.pixels.width) { showPreview(row); return; }
    if (preview_.requested) return;
    preview_.requested = true;
    auto rev = previewRevision_;
    if (pos->image) {
        auto image = liveImage(pos->id);
        if (!image || !imageWorker_->post(0, [this, rev, image] {
            try {
                auto pixels = decodePng(image->png);
                compositeWhite(pixels);
                complete(window_, [this, rev, pixels = std::move(pixels)]() mutable {
                    if (rev != previewRevision_ || !liveImage(preview_.id)) return;
                    preview_.pixels = std::move(pixels); previewTick();
                });
            } catch (const std::exception&) {
                complete(window_, [this, rev] { if (rev == previewRevision_) closePreview(); });
            }
        })) closePreview();
    } else {
        worker_->post([this, id = pos->id, rev](Database& db) {
            auto value = db.historyText(id);
            complete(window_, [this, rev, value = std::move(value)]() mutable {
                if (rev != previewRevision_) return;
                preview_.value = std::move(value); previewTick();
            });
        });
    }
}

// 优先靠主窗口右侧显示，空间不足时改在左侧或缩窄，始终限制在当前显示器工作区。
void App::showPreview(RECT anchor) {
    RECT owner{}; GetWindowRect(window_, &owner);
    MONITORINFO info{sizeof(info)};
    if (!GetMonitorInfoW(MonitorFromWindow(window_, MONITOR_DEFAULTTONEAREST), &info)) { closePreview(); return; }
    auto work = info.rcWork;
    int gap = px(8);
    int right = work.right - owner.right - gap, left = owner.left - work.left - gap;
    int maxWidth = std::min<int>(work.right - work.left, std::max({left, right, px(280)}));
    int maxHeight = (work.bottom - work.top) * 3 / 5;
    auto& p = preview_;
    int width = std::min(px(460), maxWidth), height = maxHeight;
    if (p.pixels.width) {
        double scale = std::min({1.0, double(std::min(px(660), maxWidth) - px(24)) / p.pixels.width,
            double(maxHeight - px(84)) / p.pixels.height});
        p.zoom = std::max(scale, 0.001);
        width = std::min(maxWidth, std::max(px(312), int(std::ceil(p.pixels.width * p.zoom)) + px(24)));
        height = std::min(maxHeight, std::max(px(174), int(std::ceil(p.pixels.height * p.zoom)) + px(84)));
    } else {
        p.font = CreateFontW(-px(14), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
            CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, FIXED_PITCH, L"Consolas");
        auto dc = GetDC(list_); auto old = SelectObject(dc, p.font);
        TEXTMETRICW tm{}; GetTextMetricsW(dc, &tm);
        // 测量到浮窗最大可视行数即可，长文本由只读控件负责换行和滚动。
        int line = std::max<int>(1, tm.tmHeight);
        auto wrap = wrapFieldText(dc, std::wstring_view(p.value).substr(0, 8192), width - px(54), maxHeight / line + 1);
        height = std::min(maxHeight, px(78) + std::max(3, static_cast<int>(wrap.lines.size())) * line);
        SelectObject(dc, old); ReleaseDC(list_, dc);
    }
    int x = right >= width || right >= left ? owner.right + gap : owner.left - gap - width;
    x = std::clamp<int>(x, work.left, work.right - width);
    int y = std::clamp<int>(anchor.top, work.top, work.bottom - height);
    p.window = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"QuickClipboardPreview", L"历史预览",
        WS_POPUP | WS_CLIPCHILDREN, x, y, width, height, window_, nullptr, instance_, this);
    if (!p.window) { closePreview(); return; }
    auto region = CreateRoundRectRgn(0, 0, width + 1, height + 1, px(14), px(14));
    if (region && !SetWindowRgn(p.window, region, FALSE)) DeleteObject(region);
    p.copyButton = {width - px(94), px(7), width - px(12), px(37)};
    if (!p.pixels.width) {
        p.edit = CreateWindowExW(0, MSFTEDIT_CLASS, L"", WS_CHILD | WS_VISIBLE | ES_MULTILINE | ES_READONLY |
            ES_NOHIDESEL | ES_AUTOVSCROLL | WS_VSCROLL, px(16), px(54), width - px(28), height - px(68),
            p.window, nullptr, instance_, nullptr);
        if (!p.edit) { closePreview(); return; }
        SendMessageW(p.edit, EM_SETTEXTMODE, TM_PLAINTEXT, 0);
        SendMessageW(p.edit, EM_EXLIMITTEXT, 0, static_cast<LPARAM>(p.value.size() + 1));
        SendMessageW(p.edit, WM_SETFONT, reinterpret_cast<WPARAM>(p.font), FALSE);
        SendMessageW(p.edit, EM_SETBKGNDCOLOR, 0, card_);
        CHARFORMAT2W format{}; format.cbSize = sizeof(format); format.dwMask = CFM_COLOR; format.crTextColor = ink_;
        SendMessageW(p.edit, EM_SETCHARFORMAT, SCF_ALL, reinterpret_cast<LPARAM>(&format));
        SetWindowTextW(p.edit, p.value.c_str());
        SendMessageW(p.edit, EM_SETSEL, 0, 0);
    }
    ShowWindow(p.window, SW_SHOWNOACTIVATE);
}

// 图片放大后限制平移范围，缩小到能完整显示时重新居中。
void App::clampPreviewOffset(RECT area) {
    auto& p = preview_;
    int dx = std::max(0, (int(p.pixels.width * p.zoom) - int(area.right - area.left)) / 2);
    int dy = std::max(0, (int(p.pixels.height * p.zoom) - int(area.bottom - area.top)) / 2);
    p.offset.x = std::clamp<int>(p.offset.x, -dx, dx);
    p.offset.y = std::clamp<int>(p.offset.y, -dy, dy);
}

// 以鼠标所指像素为中心进行缩放。
void App::zoomPreview(POINT point, int delta) {
    auto& p = preview_;
    RECT r{}; GetClientRect(p.window, &r);
    double fit = std::min({1.0, double(r.right - px(24)) / p.pixels.width, double(r.bottom - px(84)) / p.pixels.height});
    auto zoom = std::clamp(p.zoom * std::pow(1.2, double(delta) / WHEEL_DELTA), fit, 8.0);
    int x = point.x - r.right / 2, y = point.y - (r.bottom + px(12)) / 2;
    p.offset = {x - LONG((x - p.offset.x) * zoom / p.zoom), y - LONG((y - p.offset.y) * zoom / p.zoom)};
    p.zoom = zoom;
    InvalidateRect(p.window, nullptr, FALSE);
}

// 两种预览共用标题和复制入口，图片另提供缩放比例与拖动提示。
void App::paintPreview(HDC dc) {
    auto& p = preview_;
    RECT r{}; GetClientRect(p.window, &r);
    FillRect(dc, &r, cardBrush_);
    auto line = CreateSolidBrush(line_);
    FrameRect(dc, &r, line);
    RECT divider{px(14), px(43), r.right - px(14), px(44)};
    FillRect(dc, &divider, line); DeleteObject(line);
    bool picture = p.pixels.width != 0;
    text(dc, picture ? L"图片预览" : L"全文预览", {px(16), 0, px(84), px(43)}, bold_, ink_);
    auto detail = picture ? std::to_wstring(p.pixels.width) + L" × " + std::to_wstring(p.pixels.height) :
        std::to_wstring(p.value.size()) + L" 字符";
    text(dc, detail, {px(87), 0, p.copyButton.left - px(6), px(43)}, small_, muted_);
    auto fill = CreateSolidBrush(accentTint_); FillRect(dc, &p.copyButton, fill); DeleteObject(fill);
    text(dc, picture ? L"复制图片" : L"复制全文", p.copyButton, font_, accent_, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    if (!picture) return;
    RECT area{px(12), px(48), r.right - px(12), r.bottom - px(36)};
    FillRect(dc, &area, background_);
    clampPreviewOffset(area);
    int w = std::max(1, int(p.pixels.width * p.zoom)), h = std::max(1, int(p.pixels.height * p.zoom));
    int x = (area.left + area.right - w) / 2 + p.offset.x, y = (area.top + area.bottom - h) / 2 + p.offset.y;
    int saved = SaveDC(dc);
    IntersectClipRect(dc, area.left, area.top, area.right, area.bottom);
    drawPixels(dc, p.pixels, {x, y, x + w, y + h});
    RestoreDC(dc, saved);
    auto hint = L"滚轮缩放  ·  拖动查看     " + std::to_wstring(std::lround(p.zoom * 100)) + L"%";
    text(dc, hint, {px(10), area.bottom, r.right - px(10), r.bottom}, small_, muted_, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
}

// 选区也走应用的复制流程，防止复制预览内容时生成重复历史。
bool App::copySelection() {
    if (!preview_.edit) return false;
    CHARRANGE range{};
    SendMessageW(preview_.edit, EM_EXGETSEL, 0, reinterpret_cast<LPARAM>(&range));
    if (range.cpMax <= range.cpMin) return false;
    std::wstring value(static_cast<size_t>(range.cpMax - range.cpMin) * 2 + 1, L'\0');
    GETTEXTEX options{};
    options.cb = static_cast<DWORD>(value.size() * sizeof(wchar_t));
    options.flags = GT_SELECTION | GT_USECRLF;
    options.codepage = 1200;
    auto length = SendMessageW(preview_.edit, EM_GETTEXTEX, reinterpret_cast<WPARAM>(&options), reinterpret_cast<LPARAM>(value.data()));
    if (length <= 0) return false;
    value.resize(static_cast<size_t>(length));
    copy(std::move(value), false, false);
    return true;
}

// 浮窗保持非激活状态，向鼠标下的内容转发滚轮和选区复制，其他键仍交给主窗口。
bool App::previewInput(MSG& msg) {
    auto& p = preview_;
    if (msg.message == WM_KEYDOWN) {
        if (msg.wParam == VK_ESCAPE) { bool shown = p.window != nullptr; closePreview(); return shown; }
        if (p.window && GetKeyState(VK_CONTROL) < 0 && msg.wParam == 'C' && copySelection()) return true;
        if (p.edit && msg.hwnd == p.edit && GetKeyState(VK_CONTROL) < 0 && msg.wParam == 'A') {
            SendMessageW(p.edit, EM_SETSEL, 0, -1); return true;
        }
        if (msg.hwnd != p.edit && msg.wParam != VK_CONTROL && msg.wParam != VK_SHIFT) closePreview();
    }
    if (p.window && msg.message == WM_MOUSEWHEEL) {
        POINT pt{GET_X_LPARAM(msg.lParam), GET_Y_LPARAM(msg.lParam)};
        auto target = WindowFromPoint(pt);
        if (target == p.window || IsChild(p.window, target)) {
            if (p.edit) SendMessageW(p.edit, WM_MOUSEWHEEL, msg.wParam, msg.lParam);
            else { ScreenToClient(p.window, &pt); zoomPreview(pt, GET_WHEEL_DELTA_WPARAM(msg.wParam)); }
            return true;
        }
        closePreview();
    }
    return false;
}

LRESULT CALLBACK App::previewProc(HWND window, UINT msg, WPARAM wp, LPARAM lp) {
    auto app = reinterpret_cast<App*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        app = static_cast<App*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
    }
    if (!app) return DefWindowProcW(window, msg, wp, lp);
    try { return app->previewMessage(window, msg, wp, lp); }
    catch (const std::exception& e) { app->notice(errorText(e)); return 0; }
}

// 预览中的点击不触发历史粘贴；放大后可直接按住图片平移。
LRESULT App::previewMessage(HWND window, UINT msg, WPARAM wp, LPARAM lp) {
    auto& p = preview_;
    POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
    switch (msg) {
    case WM_ERASEBKGND: return 1;
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_PAINT: {
        PAINTSTRUCT ps{}; auto dc = BeginPaint(window, &ps);
        RECT r{}; GetClientRect(window, &r);
        auto mem = CreateCompatibleDC(dc);
        auto bitmap = CreateCompatibleBitmap(dc, r.right, r.bottom);
        auto old = SelectObject(mem, bitmap); paintPreview(mem);
        BitBlt(dc, 0, 0, r.right, r.bottom, mem, 0, 0, SRCCOPY);
        SelectObject(mem, old); DeleteObject(bitmap); DeleteDC(mem); EndPaint(window, &ps);
        return 0;
    }
    case WM_SETCURSOR:
        if (reinterpret_cast<HWND>(wp) == window) {
            GetCursorPos(&pt); ScreenToClient(window, &pt);
            SetCursor(LoadCursorW(nullptr, PtInRect(&p.copyButton, pt) ? IDC_HAND :
                (p.pixels.width && pt.y >= px(48) ? IDC_SIZEALL : IDC_ARROW))); return TRUE;
        }
        break;
    case WM_LBUTTONDOWN:
        if (PtInRect(&p.copyButton, pt)) {
            if (p.pixels.width) copyImage(p.id, false);
            else copy(p.value, false, false);
        } else if (p.pixels.width && pt.y >= px(48)) {
            p.dragging = true; p.dragStart = {pt.x - p.offset.x, pt.y - p.offset.y}; SetCapture(window);
        }
        return 0;
    case WM_MOUSEMOVE:
        if (p.dragging) {
            p.offset = {pt.x - p.dragStart.x, pt.y - p.dragStart.y};
            InvalidateRect(window, nullptr, FALSE);
        }
        return 0;
    case WM_LBUTTONUP: if (p.dragging) ReleaseCapture(); return 0;
    case WM_CAPTURECHANGED: p.dragging = false; return 0;
    case WM_CONTEXTMENU:
        if (p.edit) {
            auto menu = CreatePopupMenu();
            AppendMenuW(menu, MF_STRING, 1, L"复制选中内容");
            AppendMenuW(menu, MF_STRING, 2, L"复制全文");
            p.menu = true;
            auto choice = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, window, nullptr);
            p.menu = false; DestroyMenu(menu);
            if (choice == 1) copySelection();
            if (choice == 2 && p.edit) copy(p.value, false, false);
        }
        return 0;
    case WM_CLOSE: closePreview(); return 0;
    }
    return DefWindowProcW(window, msg, wp, lp);
}
}
