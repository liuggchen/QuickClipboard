#pragma once
#include "qrcode.hpp"
#include <deque>
#include <memory>

namespace qc {
// 原图用直通透明度的 BGRA 像素处理，只有展示时才合成背景色。
struct Pixels {
    int width{};
    int height{};
    std::vector<unsigned char> data;
};
struct HistoryImage {
    Id id{};
    Id copiedMs{};
    ULONGLONG tick{};
    std::wstring source;
    int width{};
    int height{};
    Pixels thumbnail;
    std::vector<unsigned char> png;
    size_t bytes() const { return png.capacity() + thumbnail.data.capacity(); }
};

// 从已打开的剪贴板复制独立的图片数据，不跟随文件路径读取文件。
QrImage snapshotImage();
Pixels decodeImage(const QrImage& source);
Pixels decodePng(const std::vector<unsigned char>& bytes);
// 无损编码原图，并为历史卡片生成固定尺寸以内的缩略图。
std::shared_ptr<HistoryImage> prepareImage(const QrImage& source);
void compositeWhite(Pixels& image);
void saveImagePng(const HistoryImage& image, const std::filesystem::path& path);

// 剪贴板同时提供透明 PNG 和传统位图，准备成功后再替换用户的剪贴板。
class ImageTransfer {
public:
    ImageTransfer(const HistoryImage& image, Pixels pixels);
    ~ImageTransfer();
    ImageTransfer(const ImageTransfer&) = delete;
    ImageTransfer& operator=(const ImageTransfer&) = delete;
    bool publish();
private:
    HGLOBAL png_{}, dib_{};
};

// 只在窗口线程维护缓存。历史列表仅持有图片编号，不延长图片寿命。
class ImageHistory {
public:
    bool add(std::shared_ptr<HistoryImage> image, const Settings& settings, ULONGLONG tick);
    bool prune(const Settings& settings, ULONGLONG tick);
    // 后台仅在图片过期时唤醒，显示列表时同步刷新倒计时。
    UINT nextChange(const Settings& settings, ULONGLONG tick, bool visible) const;
    void remove(Id id);
    void clear() { images_.clear(); }
    bool empty() const { return images_.empty(); }
    std::shared_ptr<const HistoryImage> find(Id id) const;
    // 只合并已加载时间范围内的图片，保留数据库原有的文本分页边界。
    void merge(std::vector<Item>& items, const std::wstring& query, bool more) const;
private:
    Id nextId_ = -2;
    std::deque<std::shared_ptr<HistoryImage>> images_;
};

// 后台处理图片，限制等待中的原始快照，避免连续截图拖慢数据库和窗口。
class ImageWorker {
public:
    ImageWorker();
    ~ImageWorker();
    bool post(size_t bytes, std::function<void()> job);
private:
    struct Task {
        size_t bytes;
        std::function<void()> run;
    };
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<Task> jobs_;
    size_t queuedBytes_{};
    bool stopping_{};
    std::thread thread_;
};
}
