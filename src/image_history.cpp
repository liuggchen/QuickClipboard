#include "image_history.hpp"
#include <ole2.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <algorithm>
#include <stdexcept>

namespace qc {
namespace {
using Microsoft::WRL::ComPtr;
void check(HRESULT result) {
    if (FAILED(result)) throw std::runtime_error("无法处理剪贴板图片。");
}

// 相同像素统一编码成不含来源元数据的 PNG，可直接比较、复制或另存。
std::vector<unsigned char> encodePng(IWICImagingFactory* factory, Pixels& pixels) {
    ComPtr<IStream> stream;
    check(CreateStreamOnHGlobal(nullptr, TRUE, &stream));
    ComPtr<IWICBitmapEncoder> encoder;
    check(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder));
    check(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache));
    ComPtr<IWICBitmapFrameEncode> frame;
    check(encoder->CreateNewFrame(&frame, nullptr));
    check(frame->Initialize(nullptr));
    check(frame->SetSize(pixels.width, pixels.height));
    auto format = GUID_WICPixelFormat32bppBGRA;
    check(frame->SetPixelFormat(&format));
    if (format != GUID_WICPixelFormat32bppBGRA) throw std::runtime_error("PNG 编码器无法保留透明度。");
    check(frame->WritePixels(pixels.height, pixels.width * 4, static_cast<UINT>(pixels.data.size()), pixels.data.data()));
    check(frame->Commit());
    check(encoder->Commit());
    STATSTG stat{};
    check(stream->Stat(&stat, STATFLAG_NONAME));
    if (!stat.cbSize.QuadPart || stat.cbSize.QuadPart > 128ull * 1024 * 1024) throw std::runtime_error("图片编码大小超出限制。");
    std::vector<unsigned char> bytes(static_cast<size_t>(stat.cbSize.QuadPart));
    check(stream->Seek({}, STREAM_SEEK_SET, nullptr));
    ULONG read{};
    check(stream->Read(bytes.data(), static_cast<ULONG>(bytes.size()), &read));
    if (read != bytes.size()) throw std::runtime_error("PNG 图片数据不完整。");
    return bytes;
}

size_t budget(const Settings& settings) {
    return static_cast<size_t>(settings.imageMemoryMiB) * 1024 * 1024;
}
}

// 预览和不支持透明 PNG 的粘贴目标使用白色底图，缓存保留透明原图。
void compositeWhite(Pixels& image) {
    for (size_t i = 0; i < image.data.size(); i += 4) {
        auto p = image.data.data() + i;
        unsigned a = p[3];
        if (a == 255) continue;
        for (int c = 0; c < 3; ++c) p[c] = static_cast<BYTE>((p[c] * a + 127) / 255 + 255 - a);
        p[3] = 255;
    }
}

// 缩略图只做一次高质量缩放，滚动时不再解码原图。
std::shared_ptr<HistoryImage> prepareImage(const QrImage& source) {
    auto pixels = decodeImage(source);
    auto image = std::make_shared<HistoryImage>();
    image->width = pixels.width;
    image->height = pixels.height;
    ComPtr<IWICImagingFactory> factory;
    check(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)));
    image->png = encodePng(factory.Get(), pixels);
    compositeWhite(pixels);
    double scale = std::min({1.0, 240.0 / pixels.width, 156.0 / pixels.height});
    if (scale == 1.0) image->thumbnail = std::move(pixels);
    else {
        ComPtr<IWICBitmap> bitmap;
        check(factory->CreateBitmapFromMemory(pixels.width, pixels.height, GUID_WICPixelFormat32bppBGRA,
            pixels.width * 4, static_cast<UINT>(pixels.data.size()), pixels.data.data(), &bitmap));
        ComPtr<IWICBitmapScaler> scaler;
        check(factory->CreateBitmapScaler(&scaler));
        auto& thumb = image->thumbnail;
        thumb.width = std::max(1, static_cast<int>(scale * pixels.width));
        thumb.height = std::max(1, static_cast<int>(scale * pixels.height));
        check(scaler->Initialize(bitmap.Get(), thumb.width, thumb.height, WICBitmapInterpolationModeFant));
        thumb.data.resize(static_cast<size_t>(thumb.width) * thumb.height * 4);
        check(scaler->CopyPixels(nullptr, thumb.width * 4, static_cast<UINT>(thumb.data.size()), thumb.data.data()));
    }
    return image;
}

// 先完整写入用户选择的目录，成功后再替换目标文件。
void saveImagePng(const HistoryImage& image, const std::filesystem::path& path) {
    GUID guid{}; check(CoCreateGuid(&guid));
    wchar_t suffix[40]{}; StringFromGUID2(guid, suffix, 40);
    auto temporary = path.parent_path() / (std::wstring(L".clipboard-") + suffix + L".tmp");
    HANDLE file = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) throw std::runtime_error("无法写入所选位置。");
    DWORD written{};
    bool ok = WriteFile(file, image.png.data(), static_cast<DWORD>(image.png.size()), &written, nullptr) && written == image.png.size();
    CloseHandle(file);
    if (!ok || !MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(temporary.c_str());
        throw std::runtime_error("图片保存失败，请检查目标文件及磁盘空间。");
    }
}

// 生成兼容旧应用的自底向上 32 位位图，像素尺寸始终与原图相同。
ImageTransfer::ImageTransfer(const HistoryImage& image, Pixels pixels) {
    compositeWhite(pixels);
    BITMAPINFOHEADER header{};
    header.biSize = sizeof(header);
    header.biWidth = pixels.width;
    header.biHeight = pixels.height;
    header.biPlanes = 1;
    header.biBitCount = 32;
    header.biSizeImage = static_cast<DWORD>(pixels.data.size());
    png_ = GlobalAlloc(GMEM_MOVEABLE, image.png.size());
    dib_ = GlobalAlloc(GMEM_MOVEABLE, sizeof(header) + pixels.data.size());
    auto png = png_ ? GlobalLock(png_) : nullptr;
    auto dib = dib_ ? static_cast<BYTE*>(GlobalLock(dib_)) : nullptr;
    if (png && dib) {
        memcpy(png, image.png.data(), image.png.size());
        memcpy(dib, &header, sizeof(header));
        size_t stride = static_cast<size_t>(pixels.width) * 4;
        for (int y = 0; y < pixels.height; ++y)
            memcpy(dib + sizeof(header) + y * stride, pixels.data.data() + (pixels.height - 1 - y) * stride, stride);
    }
    if (png) GlobalUnlock(png_);
    if (dib) GlobalUnlock(dib_);
    if (!png || !dib) {
        if (png_) GlobalFree(png_);
        if (dib_) GlobalFree(dib_);
        throw std::runtime_error("图片剪贴板内存分配失败。");
    }
}

ImageTransfer::~ImageTransfer() {
    if (png_) GlobalFree(png_);
    if (dib_) GlobalFree(dib_);
}

// 仅在成功写入时将对应内存所有权交给系统。
bool ImageTransfer::publish() {
    auto format = RegisterClipboardFormatW(L"PNG");
    if (format && SetClipboardData(format, png_)) png_ = nullptr;
    if (SetClipboardData(CF_DIB, dib_)) dib_ = nullptr;
    return !png_ || !dib_;
}

// 复制时间由采集时刻决定，后台压缩耗时不延长保留期。
bool ImageHistory::add(std::shared_ptr<HistoryImage> image, const Settings& settings, ULONGLONG tick) {
    if (!settings.imageHistory || image->bytes() > budget(settings) ||
        tick - image->tick >= settings.imageMinutes * 60000ull) return false;
    std::erase_if(images_, [&](const auto& old) { return old->png == image->png; });
    image->id = nextId_--;
    images_.push_front(std::move(image));
    prune(settings, tick);
    return true;
}

// 先清理超时图片，再按从新到旧的顺序保留数量和内存预算以内的图片。
bool ImageHistory::prune(const Settings& settings, ULONGLONG tick) {
    size_t before = images_.size(), used = 0, count = 0;
    for (const auto& image : images_) {
        used += image->bytes();
        if (!settings.imageHistory || tick - image->tick >= settings.imageMinutes * 60000ull ||
            count >= static_cast<size_t>(settings.imageCount) || used > budget(settings)) break;
        ++count;
    }
    images_.resize(count);
    return before != count;
}

// 倒计时超过一分钟按分钟更新，最后一分钟才按秒更新。
UINT ImageHistory::nextChange(const Settings& settings, ULONGLONG tick, bool visible) const {
    if (images_.empty()) return 0;
    auto delay = settings.imageMinutes * 60000ull;
    for (const auto& image : images_) {
        auto expires = image->tick + settings.imageMinutes * 60000ull;
        if (expires <= tick) return USER_TIMER_MINIMUM;
        auto left = expires - tick;
        if (visible) left = (left - 1) % (left > 60000 ? 60000 : 1000) + 1;
        delay = std::min(delay, left);
    }
    return static_cast<UINT>(delay);
}

void ImageHistory::remove(Id id) {
    std::erase_if(images_, [id](const auto& image) { return image->id == id; });
}

std::shared_ptr<const HistoryImage> ImageHistory::find(Id id) const {
    for (const auto& image : images_) if (image->id == id) return image;
    return {};
}

// 文本由 SQLite 分页，图片按时间插入当前已加载的区间，搜索可匹配来源和尺寸。
void ImageHistory::merge(std::vector<Item>& items, const std::wstring& query, bool more) const {
    std::erase_if(items, [](const Item& item) { return item.image; });
    auto boundary = more && !items.empty() ? items.back().copiedMs : 0;
    auto first = items.size();
    for (const auto& image : images_) {
        if (image->copiedMs < boundary) continue;
        auto size = std::to_wstring(image->width) + L" × " + std::to_wstring(image->height);
        auto label = L"图片 " + size + L" " + image->source;
        if (!query.empty() && FindStringOrdinal(FIND_FROMSTART, label.c_str(), -1, query.c_str(), -1, TRUE) < 0) continue;
        items.push_back({image->id, std::move(size), image->source, image->copiedMs, false, true});
    }
    if (items.size() != first) {
        auto newer = [](const Item& a, const Item& b) { return a.copiedMs > b.copiedMs; };
        std::stable_sort(items.begin() + first, items.end(), newer);
        std::inplace_merge(items.begin(), items.begin() + first, items.end(), newer);
    }
}

// 编解码使用独立 COM 线程；退出时丢弃尚未开始的工作。
ImageWorker::ImageWorker() : thread_([this] {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    for (;;) {
        Task task;
        {
            std::unique_lock lock(mutex_);
            cv_.wait(lock, [this] { return stopping_ || !jobs_.empty(); });
            if (stopping_) break;
            task = std::move(jobs_.front()); jobs_.pop_front();
            queuedBytes_ -= task.bytes;
        }
        task.run();
    }
    if (SUCCEEDED(hr)) CoUninitialize();
}) {}

ImageWorker::~ImageWorker() {
    { std::lock_guard lock(mutex_); stopping_ = true; jobs_.clear(); }
    cv_.notify_one(); thread_.join();
}

// 瞬时原始图片与长期缓存分开限流，优先响应用户主动预览和复制。
bool ImageWorker::post(size_t bytes, std::function<void()> job) {
    std::lock_guard lock(mutex_);
    if (jobs_.size() >= 32 || queuedBytes_ + bytes > 128ull * 1024 * 1024) return false;
    queuedBytes_ += bytes;
    if (bytes) jobs_.push_back({bytes, std::move(job)});
    else jobs_.push_front({0, std::move(job)});
    cv_.notify_one();
    return true;
}
}
