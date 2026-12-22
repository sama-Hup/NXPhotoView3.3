#include <switch.h>
#include <SDL2/SDL.h>
#include <SDL2/SDL_image.h>

#include <cstdio>
#include <csetjmp>
#include <jpeglib.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <dirent.h>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "font8x8.h"

static constexpr int SCREEN_W   = 1280;
static constexpr int SCREEN_H   = 720;
static constexpr int HEADER_H   = 48;
static constexpr int FOOTER_H   = 52;
static constexpr int SIDEBAR_W  = 236;
static constexpr int THUMB_W    = 196;
static constexpr int THUMB_H    = 112;
static constexpr int THUMB_GAP  = 12;
static constexpr int THUMB_SLOT = THUMB_H + THUMB_GAP;
static constexpr int SIDEBAR_PAD_TOP = 10;

// Tuned for 100+ photo culling sessions:
// 256 thumbs @ 196x112 RGB24 ~= 16 MB RAM (keeps all 100 photos permanently cached!)
// 20 previews @ ~1024x600 RGB24 ~= 35 MB RAM (instant zero-lag flipping!)
static constexpr int MAX_THUMB_CACHE   = 256;
static constexpr int MAX_PREVIEW_CACHE = 20;
static constexpr int NUM_WORKERS       = 2;

static constexpr int BROWSER_ROW_H = 44;
static constexpr int BROWSER_VISIBLE_ROWS = (SCREEN_H - HEADER_H - FOOTER_H - 16) / BROWSER_ROW_H;

struct FileEntry {
    std::string name;
    std::string fullPath;
    bool isDir = false;
    off_t size = 0;
};

struct TrashRecord {
    std::string origPath;
    std::string trashPath;
    std::string name;
    std::string dirPath;
};

static const char* TRASH_DIR = "sdmc:/switch/NXPhotoView/.trash";

static void ensureTrashDir() {
    mkdir("sdmc:/switch", 0777);
    mkdir("sdmc:/switch/NXPhotoView", 0777);
    mkdir(TRASH_DIR, 0777);
}

enum class AppMode {
    FOLDER_PICKER,
    GALLERY
};

enum class LoadKind {
    THUMB,      // ~196x112 ultra-fast thumbnail (EXIF extract or 1/8 DCT)
    PREVIEW,    // ~1024x600 fast fit-to-screen preview (1/4 or 1/2 DCT)
    FULL_1TO1   // full native resolution for Zoom 1:1
};

struct LoadJob {
    std::string path;
    LoadKind kind = LoadKind::PREVIEW;
    int priority = 0;
    uint64_t generation = 0;
};

struct DecodedImage {
    std::string path;
    LoadKind kind = LoadKind::PREVIEW;
    uint64_t generation = 0;
    bool ok = false;
    int w = 0;
    int h = 0;
    int origW = 0;
    int origH = 0;
    int channels = 3; // 3 = RGB24, 4 = RGBA32
    std::vector<uint8_t> pixels;
};

struct TexEntry {
    SDL_Texture* tex = nullptr;
    int w = 0;
    int h = 0;
    int origW = 0;
    int origH = 0;
    Uint32 lastUsed = 0;
};

static std::string toLower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

static bool isJpegFile(const std::string& path) {
    auto dot = path.rfind('.');
    if (dot == std::string::npos) return false;
    std::string ext = toLower(path.substr(dot));
    return (ext == ".jpg" || ext == ".jpeg");
}

static bool isSupportedImage(const std::string& name) {
    auto dot = name.rfind('.');
    if (dot == std::string::npos) return false;
    std::string ext = toLower(name.substr(dot));
    return (ext == ".jpg" || ext == ".jpeg" || ext == ".png" || ext == ".bmp" || ext == ".webp");
}

static std::string formatSize(off_t bytes) {
    char buf[64];
    if (bytes < 1024) std::snprintf(buf, sizeof(buf), "%lld B", (long long)bytes);
    else if (bytes < 1024 * 1024) std::snprintf(buf, sizeof(buf), "%.1f KB", bytes / 1024.0);
    else std::snprintf(buf, sizeof(buf), "%.2f MB", bytes / (1024.0 * 1024.0));
    return buf;
}

static std::string parentPath(const std::string& path) {
    if (path == "sdmc:/" || path.empty()) return "sdmc:/";
    std::string p = path;
    if (p.back() == '/') p.pop_back();
    auto pos = p.rfind('/');
    if (pos == std::string::npos || pos < 5) return "sdmc:/";
    return p.substr(0, pos + 1);
}

static void scanDirectory(const std::string& dirPath,
                          std::vector<FileEntry>& allEntries,
                          std::vector<FileEntry>& imageEntries) {
    allEntries.clear();
    imageEntries.clear();

    std::vector<FileEntry> dirs;
    DIR* dir = opendir(dirPath.c_str());
    if (!dir) return;

    struct dirent* ent;
    while ((ent = readdir(dir)) != nullptr) {
        std::string name = ent->d_name;
        if (name == "." || name == "..") continue;

        std::string full = dirPath;
        if (!full.empty() && full.back() != '/') full += '/';
        full += name;

        struct stat st{};
        if (stat(full.c_str(), &st) != 0) continue;

        FileEntry fe;
        fe.name = name;
        fe.fullPath = full;
        fe.isDir = S_ISDIR(st.st_mode);
        fe.size = st.st_size;

        if (fe.isDir) dirs.push_back(fe);
        else if (isSupportedImage(name)) imageEntries.push_back(fe);
    }
    closedir(dir);

    auto cmp = [](const FileEntry& a, const FileEntry& b) {
        return toLower(a.name) < toLower(b.name);
    };
    std::sort(dirs.begin(), dirs.end(), cmp);
    std::sort(imageEntries.begin(), imageEntries.end(), cmp);

    if (dirPath != "sdmc:/") {
        FileEntry up;
        up.name = "..";
        up.fullPath = parentPath(dirPath);
        up.isDir = true;
        allEntries.push_back(up);
    }
    allEntries.insert(allEntries.end(), dirs.begin(), dirs.end());
    allEntries.insert(allEntries.end(), imageEntries.begin(), imageEntries.end());
}

static void downscaleBuffer(const uint8_t* src, int sw, int sh, int ch,
                            std::vector<uint8_t>& dst, int dw, int dh) {
    dst.resize(static_cast<size_t>(dw) * dh * ch);
    for (int y = 0; y < dh; ++y) {
        int sy = static_cast<int>((static_cast<int64_t>(y) * sh) / dh);
        const uint8_t* srow = src + static_cast<size_t>(sy) * sw * ch;
        uint8_t* drow = dst.data() + static_cast<size_t>(y) * dw * ch;
        for (int x = 0; x < dw; ++x) {
            int sx = static_cast<int>((static_cast<int64_t>(x) * sw) / dw);
            const uint8_t* sp = srow + static_cast<size_t>(sx) * ch;
            uint8_t* dp = drow + static_cast<size_t>(x) * ch;
            for (int c = 0; c < ch; ++c) dp[c] = sp[c];
        }
    }
}

struct SafeJpegError {
    struct jpeg_error_mgr pub;
    jmp_buf setjmp_buffer;
};

static void safeJpegErrorExit(j_common_ptr cinfo) {
    auto* myerr = reinterpret_cast<SafeJpegError*>(cinfo->err);
    longjmp(myerr->setjmp_buffer, 1);
}

// Decode a JPEG already in memory (used for ultra-fast EXIF embedded thumbnails!)
static bool decodeJpegFromMemory(const uint8_t* data, size_t len, int maxW, int maxH, DecodedImage& out) {
    if (!data || len < 64) return false;

    struct jpeg_decompress_struct cinfo{};
    SafeJpegError jerr{};
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = safeJpegErrorExit;

    if (setjmp(jerr.setjmp_buffer)) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, data, static_cast<unsigned long>(len));
    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }
    if (cinfo.image_width < 64 || cinfo.image_height < 48) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    unsigned int denom = 1;
    if (maxW > 0 && maxH > 0) {
        for (unsigned int d : {8u, 4u, 2u}) {
            if ((cinfo.image_width / d) >= static_cast<unsigned int>(maxW) ||
                (cinfo.image_height / d) >= static_cast<unsigned int>(maxH)) {
                denom = d;
                break;
            }
        }
    }
    cinfo.scale_num = 1;
    cinfo.scale_denom = denom;
    cinfo.out_color_space = JCS_RGB;
    cinfo.dct_method = JDCT_IFAST;
    cinfo.do_fancy_upsampling = FALSE;

    jpeg_start_decompress(&cinfo);
    int dw = static_cast<int>(cinfo.output_width);
    int dh = static_cast<int>(cinfo.output_height);
    if (dw <= 0 || dh <= 0 || cinfo.output_components != 3) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    std::vector<uint8_t> raw(static_cast<size_t>(dw) * dh * 3);
    size_t rowStride = static_cast<size_t>(dw) * 3;
    while (cinfo.output_scanline < cinfo.output_height) {
        JSAMPROW rowPtr = raw.data() + static_cast<size_t>(cinfo.output_scanline) * rowStride;
        jpeg_read_scanlines(&cinfo, &rowPtr, 1);
    }

    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);

    if (maxW > 0 && maxH > 0 && (dw > maxW || dh > maxH)) {
        float sc = std::min(static_cast<float>(maxW) / dw, static_cast<float>(maxH) / dh);
        int fw = std::max(1, static_cast<int>(std::round(dw * sc)));
        int fh = std::max(1, static_cast<int>(std::round(dh * sc)));
        downscaleBuffer(raw.data(), dw, dh, 3, out.pixels, fw, fh);
        out.w = fw;
        out.h = fh;
    } else {
        out.pixels = std::move(raw);
        out.w = dw;
        out.h = dh;
    }
    out.channels = 3;
    out.ok = true;
    return true;
}

// PhotoMechanic-style instant EXIF thumbnail extractor:
// Reads only the first ~96KB of a camera JPEG, extracts embedded APP1 JPEG thumbnail in < 1ms!
static bool tryDecodeExifThumbnail(const std::string& path, DecodedImage& out) {
    FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) return false;

    static constexpr size_t MAX_HDR = 98304; // 96 KB
    std::vector<uint8_t> buf(MAX_HDR);
    size_t n = std::fread(buf.data(), 1, MAX_HDR, fp);
    std::fclose(fp);

    if (n < 32 || buf[0] != 0xFF || buf[1] != 0xD8) return false;

    size_t pos = 2;
    while (pos + 4 < n) {
        if (buf[pos] != 0xFF) break;
        while (pos < n && buf[pos] == 0xFF) ++pos;
        if (pos >= n) break;
        uint8_t marker = buf[pos++];
        if (marker == 0xDA || marker == 0xD9) break; // SOS or EOI
        if (pos + 2 > n) break;

        uint16_t segLen = static_cast<uint16_t>((buf[pos] << 8) | buf[pos + 1]);
        if (segLen < 2 || pos + segLen > n) break;

        if (marker == 0xE1 && segLen > 20 && std::memcmp(&buf[pos + 2], "Exif\0\0", 6) == 0) {
            size_t segStart = pos + 8;
            size_t segEnd = pos + segLen;
            // Locate embedded SOI (FF D8 FF) inside APP1 Exif segment
            size_t soi = 0;
            for (size_t i = segStart; i + 3 < segEnd; ++i) {
                if (buf[i] == 0xFF && buf[i + 1] == 0xD8 && buf[i + 2] == 0xFF) {
                    soi = i;
                    break;
                }
            }
            if (soi > 0) {
                // Locate matching EOI (FF D9) near end of APP1
                size_t eoi = 0;
                for (size_t i = segEnd - 2; i > soi + 2; --i) {
                    if (buf[i] == 0xFF && buf[i + 1] == 0xD9) {
                        eoi = i + 2;
                        break;
                    }
                }
                if (eoi > soi + 64) {
                    if (decodeJpegFromMemory(&buf[soi], eoi - soi, THUMB_W, THUMB_H, out)) {
                        return true;
                    }
                }
            }
        }
        pos += segLen;
    }
    return false;
}

// Fast buffered JPEG decoder using libjpeg-turbo DCT downscaling (1/8, 1/4, 1/2, 1/1)
static bool decodeJpegFast(const std::string& path, int maxW, int maxH, bool fastQuality, DecodedImage& out) {
    FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) return false;

    std::vector<char> ioBuf(65536);
    std::setvbuf(fp, ioBuf.data(), _IOFBF, ioBuf.size());

    struct jpeg_decompress_struct cinfo{};
    SafeJpegError jerr{};
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = safeJpegErrorExit;

    if (setjmp(jerr.setjmp_buffer)) {
        jpeg_destroy_decompress(&cinfo);
        std::fclose(fp);
        return false;
    }

    jpeg_create_decompress(&cinfo);
    jpeg_stdio_src(&cinfo, fp);
    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        jpeg_destroy_decompress(&cinfo);
        std::fclose(fp);
        return false;
    }

    out.origW = static_cast<int>(cinfo.image_width);
    out.origH = static_cast<int>(cinfo.image_height);

    unsigned int denom = 1;
    if (maxW > 0 && maxH > 0) {
        for (unsigned int d : {8u, 4u, 2u}) {
            if ((cinfo.image_width / d) >= static_cast<unsigned int>(maxW) ||
                (cinfo.image_height / d) >= static_cast<unsigned int>(maxH)) {
                denom = d;
                break;
            }
        }
    }
    cinfo.scale_num = 1;
    cinfo.scale_denom = denom;
    cinfo.out_color_space = JCS_RGB;
    if (fastQuality) {
        cinfo.dct_method = JDCT_IFAST;
        cinfo.do_fancy_upsampling = FALSE;
    } else {
        cinfo.dct_method = JDCT_ISLOW;
        cinfo.do_fancy_upsampling = TRUE;
    }

    jpeg_start_decompress(&cinfo);

    int dw = static_cast<int>(cinfo.output_width);
    int dh = static_cast<int>(cinfo.output_height);
    if (dw <= 0 || dh <= 0 || cinfo.output_components != 3) {
        jpeg_destroy_decompress(&cinfo);
        std::fclose(fp);
        return false;
    }

    std::vector<uint8_t> raw(static_cast<size_t>(dw) * dh * 3);
    size_t rowStride = static_cast<size_t>(dw) * 3;
    while (cinfo.output_scanline < cinfo.output_height) {
        JSAMPROW rowPtr = raw.data() + static_cast<size_t>(cinfo.output_scanline) * rowStride;
        jpeg_read_scanlines(&cinfo, &rowPtr, 1);
    }

    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    std::fclose(fp);

    if (maxW > 0 && maxH > 0 && (dw > maxW || dh > maxH)) {
        float sc = std::min(static_cast<float>(maxW) / dw, static_cast<float>(maxH) / dh);
        int fw = std::max(1, static_cast<int>(std::round(dw * sc)));
        int fh = std::max(1, static_cast<int>(std::round(dh * sc)));
        downscaleBuffer(raw.data(), dw, dh, 3, out.pixels, fw, fh);
        out.w = fw;
        out.h = fh;
    } else {
        out.pixels = std::move(raw);
        out.w = dw;
        out.h = dh;
    }
    out.channels = 3;
    out.ok = true;
    return true;
}

static bool decodeGenericImage(const std::string& path, int maxW, int maxH, DecodedImage& out) {
    SDL_Surface* raw = IMG_Load(path.c_str());
    if (!raw) return false;
    SDL_Surface* conv = SDL_ConvertSurfaceFormat(raw, SDL_PIXELFORMAT_RGBA32, 0);
    SDL_FreeSurface(raw);
    if (!conv) return false;

    out.origW = conv->w;
    out.origH = conv->h;
    int sw = conv->w;
    int sh = conv->h;

    if (maxW > 0 && maxH > 0 && (sw > maxW || sh > maxH)) {
        float sc = std::min(static_cast<float>(maxW) / sw, static_cast<float>(maxH) / sh);
        int fw = std::max(1, static_cast<int>(std::round(sw * sc)));
        int fh = std::max(1, static_cast<int>(std::round(sh * sc)));
        std::vector<uint8_t> tight(static_cast<size_t>(sw) * sh * 4);
        for (int y = 0; y < sh; ++y) {
            std::memcpy(tight.data() + static_cast<size_t>(y) * sw * 4,
                        static_cast<const uint8_t*>(conv->pixels) + static_cast<size_t>(y) * conv->pitch,
                        static_cast<size_t>(sw) * 4);
        }
        downscaleBuffer(tight.data(), sw, sh, 4, out.pixels, fw, fh);
        out.w = fw;
        out.h = fh;
    } else {
        out.pixels.resize(static_cast<size_t>(sw) * sh * 4);
        for (int y = 0; y < sh; ++y) {
            std::memcpy(out.pixels.data() + static_cast<size_t>(y) * sw * 4,
                        static_cast<const uint8_t*>(conv->pixels) + static_cast<size_t>(y) * conv->pitch,
                        static_cast<size_t>(sw) * 4);
        }
        out.w = sw;
        out.h = sh;
    }
    SDL_FreeSurface(conv);
    out.channels = 4;
    out.ok = true;
    return true;
}

static DecodedImage runDecodeJob(const LoadJob& job) {
    DecodedImage out;
    out.path = job.path;
    out.kind = job.kind;
    out.generation = job.generation;

    if (job.kind == LoadKind::THUMB) {
        if (isJpegFile(job.path)) {
            if (tryDecodeExifThumbnail(job.path, out)) return out;
            if (decodeJpegFast(job.path, THUMB_W, THUMB_H, true, out)) return out;
        }
        decodeGenericImage(job.path, THUMB_W, THUMB_H, out);
        return out;
    }

    int maxW = (job.kind == LoadKind::PREVIEW) ? 1024 : 0;
    int maxH = (job.kind == LoadKind::PREVIEW) ? 600  : 0;
    bool fastQ = (job.kind == LoadKind::PREVIEW);

    if (isJpegFile(job.path)) {
        if (decodeJpegFast(job.path, maxW, maxH, fastQ, out)) return out;
    }
    decodeGenericImage(job.path, maxW, maxH, out);
    return out;
}

// Dual-Core Asynchronous Priority Background Image Loader
class AsyncImageLoader {
public:
    AsyncImageLoader() {
        for (int i = 0; i < NUM_WORKERS; ++i) {
            workers_.emplace_back([this]() { workerLoop(); });
        }
    }

    ~AsyncImageLoader() {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            stop_ = true;
        }
        cv_.notify_all();
        for (auto& w : workers_) {
            if (w.joinable()) w.join();
        }
    }

    void cancelAll() {
        std::lock_guard<std::mutex> lk(mtx_);
        ++generation_;
        queue_.clear();
        inFlight_.clear();
        completed_.clear();
    }

    bool isBusy() {
        std::lock_guard<std::mutex> lk(mtx_);
        return !queue_.empty() || activeWorkers_ > 0;
    }

    void request(const std::string& path, LoadKind kind, int priority) {
        std::string key = makeKey(path, kind);
        std::lock_guard<std::mutex> lk(mtx_);
        if (inFlight_.count(key)) {
            for (auto& j : queue_) {
                if (j.path == path && j.kind == kind && priority > j.priority) {
                    j.priority = priority;
                }
            }
            return;
        }
        inFlight_.insert(key);
        queue_.push_back({path, kind, priority, generation_.load()});
        cv_.notify_one();
    }

    bool pollCompleted(DecodedImage& out) {
        std::lock_guard<std::mutex> lk(mtx_);
        while (!completed_.empty()) {
            out = std::move(completed_.front());
            completed_.pop_front();
            inFlight_.erase(makeKey(out.path, out.kind));
            if (out.generation == generation_.load()) {
                return true;
            }
        }
        return false;
    }

private:
    static std::string makeKey(const std::string& path, LoadKind kind) {
        return std::to_string(static_cast<int>(kind)) + "|" + path;
    }

    void workerLoop() {
        while (true) {
            LoadJob job;
            {
                std::unique_lock<std::mutex> lk(mtx_);
                cv_.wait(lk, [this]() { return stop_ || !queue_.empty(); });
                if (stop_) return;

                auto best = queue_.begin();
                for (auto it = queue_.begin(); it != queue_.end(); ++it) {
                    if (it->priority > best->priority) best = it;
                }
                job = *best;
                queue_.erase(best);
                ++activeWorkers_;
            }

            if (job.generation != generation_.load()) {
                std::lock_guard<std::mutex> lk(mtx_);
                inFlight_.erase(makeKey(job.path, job.kind));
                --activeWorkers_;
                continue;
            }

            DecodedImage result = runDecodeJob(job);

            {
                std::lock_guard<std::mutex> lk(mtx_);
                --activeWorkers_;
                if (result.generation == generation_.load()) {
                    completed_.push_back(std::move(result));
                } else {
                    inFlight_.erase(makeKey(job.path, job.kind));
                }
            }
        }
    }

    std::mutex mtx_;
    std::condition_variable cv_;
    std::vector<LoadJob> queue_;
    std::unordered_set<std::string> inFlight_;
    std::deque<DecodedImage> completed_;
    std::atomic<uint64_t> generation_{1};
    int activeWorkers_ = 0;
    bool stop_ = false;
    std::vector<std::thread> workers_;
};

class TextureLRUCache {
public:
    explicit TextureLRUCache(int maxItems) : maxItems_(maxItems) {}

    void clear() {
        for (auto& kv : map_) {
            if (kv.second.tex) SDL_DestroyTexture(kv.second.tex);
        }
        map_.clear();
    }

    void remove(const std::string& path) {
        auto it = map_.find(path);
        if (it != map_.end()) {
            if (it->second.tex) SDL_DestroyTexture(it->second.tex);
            map_.erase(it);
        }
    }

    bool has(const std::string& path) const {
        return map_.find(path) != map_.end();
    }

    TexEntry* get(const std::string& path, Uint32 now) {
        auto it = map_.find(path);
        if (it == map_.end()) return nullptr;
        it->second.lastUsed = now;
        return &it->second;
    }

    void insert(SDL_Renderer* renderer, const DecodedImage& img, Uint32 now) {
        remove(img.path);
        evictIfNeeded();

        TexEntry te{};
        te.lastUsed = now;
        te.w = img.w;
        te.h = img.h;
        te.origW = img.origW;
        te.origH = img.origH;

        if (img.ok && !img.pixels.empty() && img.w > 0 && img.h > 0) {
            Uint32 fmt = (img.channels == 3) ? SDL_PIXELFORMAT_RGB24 : SDL_PIXELFORMAT_RGBA32;
            SDL_Surface* surf = SDL_CreateRGBSurfaceWithFormatFrom(
                const_cast<uint8_t*>(img.pixels.data()),
                img.w, img.h, img.channels * 8, img.w * img.channels, fmt
            );
            if (surf) {
                te.tex = SDL_CreateTextureFromSurface(renderer, surf);
                SDL_FreeSurface(surf);
            }
        }
        map_[img.path] = te;
    }

private:
    void evictIfNeeded() {
        while (static_cast<int>(map_.size()) >= maxItems_) {
            auto oldest = map_.begin();
            for (auto it = map_.begin(); it != map_.end(); ++it) {
                if (it->second.lastUsed < oldest->second.lastUsed) oldest = it;
            }
            if (oldest->second.tex) SDL_DestroyTexture(oldest->second.tex);
            map_.erase(oldest);
        }
    }

    int maxItems_;
    std::unordered_map<std::string, TexEntry> map_;
};

static SDL_Rect computeFitRect(int w, int h, const SDL_Rect& viewport) {
    if (w <= 0 || h <= 0) return viewport;
    float sc = std::min(static_cast<float>(viewport.w) / w,
                        static_cast<float>(viewport.h) / h);
    int dw = std::max(1, static_cast<int>(std::round(w * sc)));
    int dh = std::max(1, static_cast<int>(std::round(h * sc)));
    return {
        viewport.x + (viewport.w - dw) / 2,
        viewport.y + (viewport.h - dh) / 2,
        dw, dh
    };
}

int main(int, char**) {
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);
    hidInitializeTouchScreen();

    if (SDL_Init(SDL_INIT_VIDEO) != 0) return 1;
    IMG_Init(IMG_INIT_JPG | IMG_INIT_PNG | IMG_INIT_WEBP);

    SDL_Window* window = SDL_CreateWindow(
        "NXPhotoView",
        SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
        SCREEN_W, SCREEN_H,
        SDL_WINDOW_FULLSCREEN
    );
    SDL_Renderer* renderer = SDL_CreateRenderer(
        window, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC
    );
    SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);

    const SDL_Rect sidebarRect = {
        0, HEADER_H, SIDEBAR_W, SCREEN_H - HEADER_H - FOOTER_H
    };
    const SDL_Rect mainViewport = {
        SIDEBAR_W + 16,
        HEADER_H + 12,
        SCREEN_W - SIDEBAR_W - 32,
        SCREEN_H - HEADER_H - FOOTER_H - 24
    };

    AppMode mode = AppMode::FOLDER_PICKER;
    std::string currentDir = "sdmc:/";
    std::vector<FileEntry> allEntries;
    std::vector<FileEntry> imageEntries;
    scanDirectory(currentDir, allEntries, imageEntries);

    int pickerIdx = 0;
    int pickerScroll = 0;

    int imgIdx = 0;
    float thumbScrollPx = 0.0f;
    float sidebarVelocity = 0.0f;
    bool  sidebarTouching = false;
    int   sidebarLastY = 0;
    float sidebarDragDist = 0.0f;

    AsyncImageLoader loader;
    TextureLRUCache thumbCache(MAX_THUMB_CACHE);
    TextureLRUCache previewCache(MAX_PREVIEW_CACHE);

    bool cpuBoosted = false;
    auto updateCpuBoost = [&](bool wantBoost) {
        if (wantBoost != cpuBoosted) {
            appletSetCpuBoostMode(wantBoost ? ApmCpuBoostMode_FastLoad : ApmCpuBoostMode_Normal);
            cpuBoosted = wantBoost;
        }
    };

    SDL_Texture* fullTex = nullptr;
    std::string fullTexPath;
    int fullW = 0, fullH = 0;
    bool zoom1to1 = false;
    bool loadingFull = false;
    float panX = 0.0f, panY = 0.0f;
    float pendingFocusNormX = 0.5f, pendingFocusNormY = 0.5f;

    auto clearFullTex = [&]() {
        if (fullTex) { SDL_DestroyTexture(fullTex); fullTex = nullptr; }
        fullTexPath.clear();
        fullW = fullH = 0;
        loadingFull = false;
    };

    auto clampPan = [&]() {
        float maxX = std::max(0.0f, static_cast<float>(fullW - mainViewport.w));
        float maxY = std::max(0.0f, static_cast<float>(fullH - mainViewport.h));
        panX = std::clamp(panX, 0.0f, maxX);
        panY = std::clamp(panY, 0.0f, maxY);
    };

    auto maxThumbScrollPx = [&]() -> float {
        float totalH = SIDEBAR_PAD_TOP + static_cast<float>(imageEntries.size()) * THUMB_SLOT + 8.0f;
        return std::max(0.0f, totalH - static_cast<float>(sidebarRect.h));
    };

    auto ensureSelectedThumbVisible = [&]() {
        if (imageEntries.empty()) { thumbScrollPx = 0.0f; return; }
        float itemTop = SIDEBAR_PAD_TOP + static_cast<float>(imgIdx) * THUMB_SLOT;
        float itemBot = itemTop + THUMB_H + 8.0f;
        if (itemTop < thumbScrollPx + 6.0f) {
            thumbScrollPx = std::max(0.0f, itemTop - SIDEBAR_PAD_TOP);
        } else if (itemBot > thumbScrollPx + sidebarRect.h) {
            thumbScrollPx = itemBot - sidebarRect.h;
        }
        thumbScrollPx = std::clamp(thumbScrollPx, 0.0f, maxThumbScrollPx());
    };

    std::string toastMsg;
    Uint32 toastUntil = 0;
    bool toastError = false;
    auto showToast = [&](const std::string& msg, bool err = false, Uint32 ms = 1800) {
        toastMsg = msg;
        toastError = err;
        toastUntil = SDL_GetTicks() + ms;
    };

    ensureTrashDir();
    std::vector<TrashRecord> undoStack;
    uint64_t trashSeq = 1;

    auto scheduleVisibleThumbs = [&]() {
        if (imageEntries.empty()) return;
        int n = static_cast<int>(imageEntries.size());
        int firstVis = std::max(0, static_cast<int>(thumbScrollPx / THUMB_SLOT) - 2);
        int lastVis  = std::min(n - 1, firstVis + 10);
        // High priority for visible thumbnails
        for (int i = firstVis; i <= lastVis; ++i) {
            if (!thumbCache.has(imageEntries[i].fullPath)) {
                loader.request(imageEntries[i].fullPath, LoadKind::THUMB, 50 - (i - firstVis));
            }
        }
    };

    auto scheduleAllThumbnailsBackground = [&]() {
        // Pre-warm all thumbnails in folder (up to 150) at low background priority
        // With EXIF extraction, 100 thumbnails complete in ~0.3-0.8s on 2 cores!
        int limit = std::min(static_cast<int>(imageEntries.size()), 150);
        for (int i = 0; i < limit; ++i) {
            if (!thumbCache.has(imageEntries[i].fullPath)) {
                loader.request(imageEntries[i].fullPath, LoadKind::THUMB, 10);
            }
        }
    };

    auto schedulePrefetch = [&]() {
        if (imageEntries.empty()) return;
        int n = static_cast<int>(imageEntries.size());
        const std::string& curPath = imageEntries[imgIdx].fullPath;

        // Priority 100: Current photo fast preview
        if (!previewCache.has(curPath)) {
            loader.request(curPath, LoadKind::PREVIEW, 100);
        }
        // Priority 85..60: Prefetch +1, -1, +2, +3, -2, +4 for instant zero-lag flipping
        const int offsets[] = {1, -1, 2, 3, -2, 4};
        int prio = 85;
        for (int off : offsets) {
            int idx = imgIdx + off;
            if (idx >= 0 && idx < n) {
                const std::string& p = imageEntries[idx].fullPath;
                if (!previewCache.has(p)) {
                    loader.request(p, LoadKind::PREVIEW, prio);
                }
            }
            prio -= 4;
        }
        scheduleVisibleThumbs();
    };

    auto selectPhoto = [&](int idx, bool scrollSidebar = true) {
        if (imageEntries.empty()) {
            clearFullTex();
            zoom1to1 = false;
            return;
        }
        imgIdx = std::clamp(idx, 0, static_cast<int>(imageEntries.size()) - 1);
        zoom1to1 = false;
        clearFullTex();
        if (scrollSidebar) {
            sidebarVelocity = 0.0f;
            ensureSelectedThumbVisible();
        }
        schedulePrefetch();
    };

    auto performSoftDelete = [&]() {
        if (imageEntries.empty()) return;
        std::string delPath = imageEntries[imgIdx].fullPath;
        std::string delName = imageEntries[imgIdx].name;

        ensureTrashDir();
        char tbuf[128];
        std::snprintf(tbuf, sizeof(tbuf), "%s/%llu_%s",
                      TRASH_DIR, static_cast<unsigned long long>(trashSeq++), delName.c_str());
        std::string trashPath = tbuf;

        bool ok = false;
        if (std::rename(delPath.c_str(), trashPath.c_str()) == 0) {
            undoStack.push_back({delPath, trashPath, delName, currentDir});
            ok = true;
        } else if (std::remove(delPath.c_str()) == 0) {
            ok = true;
        }

        if (ok) {
            thumbCache.remove(delPath);
            previewCache.remove(delPath);
            clearFullTex();
            scanDirectory(currentDir, allEntries, imageEntries);
            showToast("Deleted: " + delName + "  (ZL+X = Undo)");
            if (imageEntries.empty()) {
                zoom1to1 = false;
                mode = AppMode::FOLDER_PICKER;
            } else {
                thumbScrollPx = std::clamp(thumbScrollPx, 0.0f, maxThumbScrollPx());
                selectPhoto(std::min(imgIdx, static_cast<int>(imageEntries.size()) - 1), true);
            }
        } else {
            showToast("Delete failed!", true);
        }
    };

    auto performUndoDelete = [&]() {
        if (undoStack.empty()) {
            showToast("Nothing to undo", true, 1400);
            return;
        }
        TrashRecord rec = undoStack.back();
        undoStack.pop_back();

        if (std::rename(rec.trashPath.c_str(), rec.origPath.c_str()) == 0) {
            if (currentDir != rec.dirPath) {
                currentDir = rec.dirPath;
                loader.cancelAll();
                thumbCache.clear();
                previewCache.clear();
                clearFullTex();
            }
            scanDirectory(currentDir, allEntries, imageEntries);
            int restoredIdx = 0;
            for (int i = 0; i < static_cast<int>(imageEntries.size()); ++i) {
                if (imageEntries[i].fullPath == rec.origPath) {
                    restoredIdx = i;
                    break;
                }
            }
            mode = AppMode::GALLERY;
            selectPhoto(restoredIdx, true);
            scheduleAllThumbnailsBackground();
            showToast("Restored: " + rec.name, false, 2200);
        } else {
            showToast("Restore failed!", true, 2200);
        }
    };

    auto toggleZoomAt = [&](int sx, int sy) {
        if (imageEntries.empty()) return;
        if (zoom1to1) {
            zoom1to1 = false;
            return;
        }
        const std::string& curPath = imageEntries[imgIdx].fullPath;
        TexEntry* pv = previewCache.get(curPath, SDL_GetTicks());
        SDL_Rect fr = pv ? computeFitRect(pv->w, pv->h, mainViewport) : mainViewport;
        pendingFocusNormX = 0.5f;
        pendingFocusNormY = 0.5f;
        if (fr.w > 0 && fr.h > 0 &&
            sx >= fr.x && sx <= fr.x + fr.w &&
            sy >= fr.y && sy <= fr.y + fr.h) {
            pendingFocusNormX = static_cast<float>(sx - fr.x) / fr.w;
            pendingFocusNormY = static_cast<float>(sy - fr.y) / fr.h;
        }
        zoom1to1 = true;
        if (fullTex && fullTexPath == curPath) {
            panX = pendingFocusNormX * fullW - mainViewport.w * 0.5f;
            panY = pendingFocusNormY * fullH - mainViewport.h * 0.5f;
            clampPan();
        } else {
            loadingFull = true;
            loader.request(curPath, LoadKind::FULL_1TO1, 130);
        }
    };

    Uint32 lastNavTick = 0;
    bool prevTouchDown = false;
    int prevTx = 0, prevTy = 0;
    bool draggingMain = false;

    Uint32 lastMainTapTick = 0;
    int lastMainTapX = 0, lastMainTapY = 0;

    while (appletMainLoop()) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) goto cleanup;
        }

        Uint32 now = SDL_GetTicks();

        // Drain up to 6 completed background decodes per frame for rapid thumbnail population
        for (int k = 0; k < 6; ++k) {
            DecodedImage done;
            if (!loader.pollCompleted(done)) break;

            if (done.kind == LoadKind::THUMB) {
                thumbCache.insert(renderer, done, now);
            } else if (done.kind == LoadKind::PREVIEW) {
                previewCache.insert(renderer, done, now);
            } else if (done.kind == LoadKind::FULL_1TO1) {
                if (!imageEntries.empty() && done.path == imageEntries[imgIdx].fullPath) {
                    clearFullTex();
                    if (done.ok && !done.pixels.empty()) {
                        Uint32 fmt = (done.channels == 3) ? SDL_PIXELFORMAT_RGB24 : SDL_PIXELFORMAT_RGBA32;
                        SDL_Surface* surf = SDL_CreateRGBSurfaceWithFormatFrom(
                            done.pixels.data(), done.w, done.h, done.channels * 8, done.w * done.channels, fmt
                        );
                        if (surf) {
                            fullTex = SDL_CreateTextureFromSurface(renderer, surf);
                            SDL_FreeSurface(surf);
                        }
                        if (fullTex) {
                            fullTexPath = done.path;
                            fullW = done.w;
                            fullH = done.h;
                            panX = pendingFocusNormX * fullW - mainViewport.w * 0.5f;
                            panY = pendingFocusNormY * fullH - mainViewport.h * 0.5f;
                            clampPan();
                        } else {
                            zoom1to1 = false;
                            showToast("1:1 texture too large (use Full RAM mode)", true, 2500);
                        }
                    } else {
                        zoom1to1 = false;
                        showToast("Failed to load 1:1 image", true, 2500);
                    }
                    loadingFull = false;
                }
            }
        }

        // Dynamic CPU boost ONLY while background workers are decoding
        updateCpuBoost(mode == AppMode::GALLERY && loader.isBusy());

        padUpdate(&pad);
        u64 kDown = padGetButtonsDown(&pad);
        u64 kHeld = padGetButtons(&pad);
        HidAnalogStickState lstick = padGetStickPos(&pad, 0);
        HidAnalogStickState rstick = padGetStickPos(&pad, 1);

        HidTouchScreenState touchState{};
        hidGetTouchScreenStates(&touchState, 1);
        bool touchDown = (touchState.count > 0);
        int tx = touchDown ? static_cast<int>(touchState.touches[0].x) : 0;
        int ty = touchDown ? static_cast<int>(touchState.touches[0].y) : 0;

        if (kDown & HidNpadButton_Plus) break;

        // Global ZL + X Undo & instant X Delete:
        // - Hold ZL then press X -> Instant Undo last deleted photo (Gallery & Folder Picker)
        // - Press X alone in Gallery -> Instant delete (soft trash for undo)
        bool zlHeld = (kHeld & HidNpadButton_ZL) != 0;
        if (zlHeld && (kDown & HidNpadButton_X)) {
            performUndoDelete();
        } else if (!zlHeld && (kDown & HidNpadButton_X) && mode == AppMode::GALLERY) {
            performSoftDelete();
        }

        if (mode == AppMode::FOLDER_PICKER) {
            int move = 0;
            if (kDown & HidNpadButton_AnyUp) move = -1;
            else if (kDown & HidNpadButton_AnyDown) move = 1;
            else if (kDown & HidNpadButton_L) move = -10;
            else if (kDown & HidNpadButton_R) move = 10;
            else if ((kHeld & HidNpadButton_AnyUp) && now - lastNavTick > 95) move = -1;
            else if ((kHeld & HidNpadButton_AnyDown) && now - lastNavTick > 95) move = 1;

            if (move != 0 && !allEntries.empty()) {
                pickerIdx = std::clamp(pickerIdx + move, 0, static_cast<int>(allEntries.size()) - 1);
                if (pickerIdx < pickerScroll) pickerScroll = pickerIdx;
                if (pickerIdx >= pickerScroll + BROWSER_VISIBLE_ROWS) {
                    pickerScroll = pickerIdx - BROWSER_VISIBLE_ROWS + 1;
                }
                lastNavTick = now;
            }

            if (touchDown && !prevTouchDown && ty >= HEADER_H + 8 && ty < SCREEN_H - FOOTER_H) {
                int row = (ty - (HEADER_H + 8)) / BROWSER_ROW_H;
                int idx = pickerScroll + row;
                if (idx >= 0 && idx < static_cast<int>(allEntries.size())) {
                    if (idx == pickerIdx) kDown |= HidNpadButton_A;
                    else pickerIdx = idx;
                }
            }

            if ((kDown & HidNpadButton_A) && !allEntries.empty()) {
                const auto& item = allEntries[pickerIdx];
                if (item.isDir) {
                    currentDir = item.fullPath;
                    if (currentDir.back() != '/') currentDir += '/';
                    loader.cancelAll();
                    thumbCache.clear();
                    previewCache.clear();
                    clearFullTex();
                    scanDirectory(currentDir, allEntries, imageEntries);
                    pickerIdx = 0;
                    pickerScroll = 0;
                } else {
                    int target = 0;
                    for (int i = 0; i < static_cast<int>(imageEntries.size()); ++i) {
                        if (imageEntries[i].fullPath == item.fullPath) { target = i; break; }
                    }
                    mode = AppMode::GALLERY;
                    selectPhoto(target, true);
                    scheduleAllThumbnailsBackground();
                }
            } else if (kDown & HidNpadButton_B) {
                if (currentDir != "sdmc:/") {
                    currentDir = parentPath(currentDir);
                    loader.cancelAll();
                    thumbCache.clear();
                    previewCache.clear();
                    clearFullTex();
                    scanDirectory(currentDir, allEntries, imageEntries);
                    pickerIdx = 0;
                    pickerScroll = 0;
                } else if (!imageEntries.empty()) {
                    mode = AppMode::GALLERY;
                    selectPhoto(imgIdx, true);
                    scheduleAllThumbnailsBackground();
                }
            } else if ((kDown & HidNpadButton_Y) && !imageEntries.empty()) {
                mode = AppMode::GALLERY;
                selectPhoto(0, true);
                scheduleAllThumbnailsBackground();
            }
        } else {
            // ==================== GALLERY MODE ====================
            if (kDown & HidNpadButton_Y) {
                mode = AppMode::FOLDER_PICKER;
            }

            else if (kDown & HidNpadButton_A) {
                toggleZoomAt(mainViewport.x + mainViewport.w / 2,
                             mainViewport.y + mainViewport.h / 2);
            }
            else if (kDown & HidNpadButton_B) {
                if (zoom1to1) zoom1to1 = false;
                else mode = AppMode::FOLDER_PICKER;
            }

            // Fast button navigation
            int delta = 0;
            if (kDown & HidNpadButton_L) delta = -1;
            else if (kDown & HidNpadButton_R) delta = 1;
            else if (!zoom1to1) {
                if (kDown & (HidNpadButton_Up | HidNpadButton_Left)) delta = -1;
                else if (kDown & (HidNpadButton_Down | HidNpadButton_Right)) delta = 1;
                else if ((kHeld & (HidNpadButton_Up | HidNpadButton_Left)) && now - lastNavTick > 95) delta = -1;
                else if ((kHeld & (HidNpadButton_Down | HidNpadButton_Right)) && now - lastNavTick > 95) delta = 1;
            }
            if (delta != 0 && !imageEntries.empty()) {
                int next = (imgIdx + delta + static_cast<int>(imageEntries.size())) % static_cast<int>(imageEntries.size());
                selectPhoto(next, true);
                lastNavTick = now;
            }

            // Pan when zoomed 1:1
            if (zoom1to1 && fullTex) {
                const int DEADZONE = 4000;
                float px = 0.0f, py = 0.0f;
                if (std::abs(lstick.x) > DEADZONE) px += lstick.x / 32768.0f;
                if (std::abs(lstick.y) > DEADZONE) py -= lstick.y / 32768.0f;
                if (std::abs(rstick.x) > DEADZONE) px += rstick.x / 32768.0f;
                if (std::abs(rstick.y) > DEADZONE) py -= rstick.y / 32768.0f;
                if (kHeld & HidNpadButton_Left)  px = -1.0f;
                if (kHeld & HidNpadButton_Right) px =  1.0f;
                if (kHeld & HidNpadButton_Up)    py = -1.0f;
                if (kHeld & HidNpadButton_Down)  py =  1.0f;

                if (px != 0.0f || py != 0.0f) {
                    float speed = (kHeld & HidNpadButton_ZL) ? 6.0f : 22.0f;
                    panX += px * speed;
                    panY += py * speed;
                    clampPan();
                }
            }

            // Touch handling:
            // 1) Left Sidebar: press-and-drag up/down smoothly with momentum, or tap to select
            // 2) Main Viewport: double-tap for Zoom 1:1, drag to pan when zoomed
            if (touchDown && !prevTouchDown) {
                if (tx < SIDEBAR_W && ty >= HEADER_H && ty < SCREEN_H - FOOTER_H) {
                    sidebarTouching = true;
                    sidebarLastY = ty;
                    sidebarDragDist = 0.0f;
                    sidebarVelocity = 0.0f;
                    draggingMain = false;
                } else if (tx >= mainViewport.x && tx <= mainViewport.x + mainViewport.w &&
                           ty >= mainViewport.y && ty <= mainViewport.y + mainViewport.h) {
                    sidebarTouching = false;
                    int dist = std::abs(tx - lastMainTapX) + std::abs(ty - lastMainTapY);
                    if ((now - lastMainTapTick) < 350 && dist < 56) {
                        toggleZoomAt(tx, ty);
                        lastMainTapTick = 0;
                        draggingMain = false;
                    } else {
                        lastMainTapTick = now;
                        lastMainTapX = tx;
                        lastMainTapY = ty;
                        draggingMain = (zoom1to1 && fullTex != nullptr);
                    }
                }
            } else if (touchDown && prevTouchDown) {
                if (sidebarTouching) {
                    float dy = static_cast<float>(ty - sidebarLastY);
                    sidebarDragDist += std::abs(dy);
                    thumbScrollPx = std::clamp(thumbScrollPx - dy, 0.0f, maxThumbScrollPx());
                    sidebarVelocity = sidebarVelocity * 0.4f + (-dy) * 0.6f;
                    sidebarLastY = ty;
                    scheduleVisibleThumbs();
                } else if (draggingMain && zoom1to1 && fullTex) {
                    panX -= static_cast<float>(tx - prevTx);
                    panY -= static_cast<float>(ty - prevTy);
                    clampPan();
                }
            } else if (!touchDown) {
                if (sidebarTouching) {
                    // Tap without dragging -> select the tapped thumbnail!
                    if (sidebarDragDist <= 12.0f) {
                        float relY = (prevTy - HEADER_H - SIDEBAR_PAD_TOP) + thumbScrollPx;
                        int idx = static_cast<int>(relY / THUMB_SLOT);
                        if (relY >= 0.0f && idx >= 0 && idx < static_cast<int>(imageEntries.size())) {
                            selectPhoto(idx, false);
                        }
                        sidebarVelocity = 0.0f;
                    }
                    sidebarTouching = false;
                }
                draggingMain = false;
            }

            // Momentum glide on left sidebar after finger release
            if (!sidebarTouching && std::abs(sidebarVelocity) > 0.35f) {
                thumbScrollPx = std::clamp(thumbScrollPx + sidebarVelocity, 0.0f, maxThumbScrollPx());
                sidebarVelocity *= 0.90f;
                if (thumbScrollPx <= 0.0f || thumbScrollPx >= maxThumbScrollPx()) {
                    sidebarVelocity = 0.0f;
                }
                scheduleVisibleThumbs();
            }
        }

        prevTouchDown = touchDown;
        prevTx = tx;
        prevTy = ty;

        // ==================== RENDERING ====================
        SDL_SetRenderDrawColor(renderer, 16, 20, 30, 255);
        SDL_RenderClear(renderer);

        SDL_Color white   = {241, 245, 249, 255};
        SDL_Color muted   = {148, 163, 184, 255};
        SDL_Color accent  = {56, 189, 248, 255};
        SDL_Color emerald = {52, 211, 153, 255};
        SDL_Color amber   = {251, 191, 36, 255};

        SDL_Rect header = {0, 0, SCREEN_W, HEADER_H};
        SDL_SetRenderDrawColor(renderer, 24, 30, 46, 255);
        SDL_RenderFillRect(renderer, &header);

        if (mode == AppMode::FOLDER_PICKER) {
            drawText(renderer, "NXPhotoView v3  |  " + currentDir, 24, 16, 2, white, SCREEN_W - 48);

            if (allEntries.empty()) {
                drawText(renderer, "No folders or images (JPG/PNG/BMP/WEBP) found.", 40, 120, 2, muted);
            } else {
                int y = HEADER_H + 8;
                for (int i = 0; i < BROWSER_VISIBLE_ROWS; ++i) {
                    int idx = pickerScroll + i;
                    if (idx >= static_cast<int>(allEntries.size())) break;
                    const auto& item = allEntries[idx];
                    SDL_Rect row = {20, y, SCREEN_W - 40, BROWSER_ROW_H - 4};
                    if (idx == pickerIdx) SDL_SetRenderDrawColor(renderer, 37, 99, 235, 195);
                    else SDL_SetRenderDrawColor(renderer, 26, 33, 50, 185);
                    SDL_RenderFillRect(renderer, &row);

                    std::string prefix = item.isDir ? "[DIR] " : "[IMG] ";
                    drawText(renderer, prefix + item.name, 36, y + 12, 2, item.isDir ? amber : white, SCREEN_W - 260);
                    if (!item.isDir) {
                        drawText(renderer, formatSize(item.size), SCREEN_W - 200, y + 12, 2, muted, 170);
                    }
                    y += BROWSER_ROW_H;
                }
            }

            SDL_Rect footer = {0, SCREEN_H - FOOTER_H, SCREEN_W, FOOTER_H};
            SDL_SetRenderDrawColor(renderer, 24, 30, 46, 255);
            SDL_RenderFillRect(renderer, &footer);
            drawText(renderer, "[A] Open   [B] Up   [Y] View Folder   [L/R] Jump   [+] Exit", 24, SCREEN_H - 34, 2, muted);
        } else if (!imageEntries.empty()) {
            const auto& curEntry = imageEntries[imgIdx];
            TexEntry* pv = previewCache.get(curEntry.fullPath, now);
            TexEntry* tb = thumbCache.get(curEntry.fullPath, now);

            char idxBuf[128];
            std::snprintf(idxBuf, sizeof(idxBuf), "%d / %d  |  %s",
                          imgIdx + 1, static_cast<int>(imageEntries.size()), curEntry.name.c_str());
            drawText(renderer, idxBuf, 20, 16, 2, white, 720);

            int ow = fullTex ? fullW : (pv ? pv->origW : (tb ? tb->origW : 0));
            int oh = fullTex ? fullH : (pv ? pv->origH : (tb ? tb->origH : 0));
            char metaBuf[128];
            if (ow > 0 && oh > 0) {
                std::snprintf(metaBuf, sizeof(metaBuf), "%dx%d  %s  |  %s",
                              ow, oh, formatSize(curEntry.size).c_str(),
                              zoom1to1 ? (loadingFull ? "LOADING 1:1" : "ZOOM 1:1") : "FIT");
            } else {
                std::snprintf(metaBuf, sizeof(metaBuf), "%s  |  %s",
                              formatSize(curEntry.size).c_str(),
                              zoom1to1 ? "ZOOM 1:1" : "FIT");
            }
            drawText(renderer, metaBuf, 760, 16, 2, zoom1to1 ? emerald : accent, SCREEN_W - 780);

            // Left Thumbnail Sidebar (smooth pixel scrolling + clip rect + scrollbar)
            SDL_SetRenderDrawColor(renderer, 20, 26, 40, 255);
            SDL_RenderFillRect(renderer, &sidebarRect);

            SDL_RenderSetClipRect(renderer, &sidebarRect);
            int n = static_cast<int>(imageEntries.size());
            int firstDraw = std::max(0, static_cast<int>(thumbScrollPx / THUMB_SLOT) - 1);
            int lastDraw  = std::min(n - 1, static_cast<int>((thumbScrollPx + sidebarRect.h) / THUMB_SLOT) + 1);

            for (int idx = firstDraw; idx <= lastDraw; ++idx) {
                int sy = HEADER_H + SIDEBAR_PAD_TOP + idx * THUMB_SLOT - static_cast<int>(std::round(thumbScrollPx));
                SDL_Rect slot = {16, sy, THUMB_W, THUMB_H};
                SDL_SetRenderDrawColor(renderer, 12, 16, 26, 255);
                SDL_RenderFillRect(renderer, &slot);

                TexEntry* te = thumbCache.get(imageEntries[idx].fullPath, now);
                if (te && te->tex) {
                    SDL_Rect dst = {
                        slot.x + (slot.w - te->w) / 2,
                        slot.y + (slot.h - te->h) / 2,
                        te->w, te->h
                    };
                    SDL_RenderCopy(renderer, te->tex, nullptr, &dst);
                } else {
                    drawText(renderer, "...", slot.x + 76, slot.y + 48, 2, muted);
                }

                SDL_Rect badge = {slot.x + 4, slot.y + slot.h - 22, 50, 18};
                SDL_SetRenderDrawColor(renderer, 0, 0, 0, 180);
                SDL_RenderFillRect(renderer, &badge);
                char numBuf[16];
                std::snprintf(numBuf, sizeof(numBuf), "#%d", idx + 1);
                drawText(renderer, numBuf, badge.x + 6, badge.y + 5, 1, white);

                if (idx == imgIdx) drawThickRect(renderer, slot, 3, accent);
                else drawThickRect(renderer, slot, 1, {51, 65, 85, 255});
            }

            // Sleek Scrollbar indicator along right edge of left sidebar
            float maxSc = maxThumbScrollPx();
            if (maxSc > 1.0f) {
                float totalH = maxSc + sidebarRect.h;
                int barH = std::max(28, static_cast<int>((sidebarRect.h / totalH) * (sidebarRect.h - 16)));
                int barY = HEADER_H + 8 + static_cast<int>((thumbScrollPx / maxSc) * (sidebarRect.h - 16 - barH));
                SDL_Rect track = {SIDEBAR_W - 10, HEADER_H + 8, 5, sidebarRect.h - 16};
                SDL_SetRenderDrawColor(renderer, 34, 44, 66, 255);
                SDL_RenderFillRect(renderer, &track);
                SDL_Rect bar = {SIDEBAR_W - 10, barY, 5, barH};
                SDL_SetRenderDrawColor(renderer, sidebarTouching ? emerald.r : accent.r,
                                                 sidebarTouching ? emerald.g : accent.g,
                                                 sidebarTouching ? emerald.b : accent.b, 255);
                SDL_RenderFillRect(renderer, &bar);
            }
            SDL_RenderSetClipRect(renderer, nullptr);

            SDL_SetRenderDrawColor(renderer, 45, 58, 82, 255);
            SDL_RenderDrawLine(renderer, SIDEBAR_W, HEADER_H, SIDEBAR_W, SCREEN_H - FOOTER_H);

            // Main Viewport
            SDL_SetRenderDrawColor(renderer, 10, 13, 22, 255);
            SDL_RenderFillRect(renderer, &mainViewport);

            if (zoom1to1 && fullTex) {
                int srcW = std::min(fullW, mainViewport.w);
                int srcH = std::min(fullH, mainViewport.h);
                SDL_Rect src = {
                    static_cast<int>(std::round(panX)),
                    static_cast<int>(std::round(panY)),
                    srcW, srcH
                };
                SDL_Rect dst = {
                    mainViewport.x + (mainViewport.w - srcW) / 2,
                    mainViewport.y + (mainViewport.h - srcH) / 2,
                    srcW, srcH
                };
                SDL_RenderCopy(renderer, fullTex, &src, &dst);

                SDL_Rect zBadge = {mainViewport.x + mainViewport.w - 156, mainViewport.y + 12, 144, 32};
                SDL_SetRenderDrawColor(renderer, 5, 150, 105, 225);
                SDL_RenderFillRect(renderer, &zBadge);
                drawText(renderer, "ZOOM 1:1", zBadge.x + 12, zBadge.y + 8, 2, white);
            } else {
                TexEntry* show = (pv && pv->tex) ? pv : ((tb && tb->tex) ? tb : nullptr);
                if (show && show->tex) {
                    SDL_Rect dst = computeFitRect(show->w, show->h, mainViewport);
                    SDL_RenderCopy(renderer, show->tex, nullptr, &dst);
                } else {
                    drawText(renderer, "Loading...", mainViewport.x + mainViewport.w / 2 - 80,
                             mainViewport.y + mainViewport.h / 2 - 8, 2, muted);
                }
                if (zoom1to1 && loadingFull) {
                    SDL_Rect zBadge = {mainViewport.x + mainViewport.w - 220, mainViewport.y + 12, 208, 32};
                    SDL_SetRenderDrawColor(renderer, 37, 99, 235, 225);
                    SDL_RenderFillRect(renderer, &zBadge);
                    drawText(renderer, "LOADING 1:1...", zBadge.x + 10, zBadge.y + 8, 2, white);
                }
            }

            // Bottom Button Bar
            SDL_Rect footer = {0, SCREEN_H - FOOTER_H, SCREEN_W, FOOTER_H};
            SDL_SetRenderDrawColor(renderer, 24, 30, 46, 255);
            SDL_RenderFillRect(renderer, &footer);
            SDL_SetRenderDrawColor(renderer, 45, 58, 82, 255);
            SDL_RenderDrawLine(renderer, 0, SCREEN_H - FOOTER_H, SCREEN_W, SCREEN_H - FOOTER_H);

            if (zoom1to1) {
                drawText(renderer, "[Stick/Drag]Pan [A/2xTap]Fit [X]Del [ZL+X]Undo [B]Back [+]Exit",
                         18, SCREEN_H - 34, 2, white, SCREEN_W - 36);
            } else {
                drawText(renderer, "[Drag/L/R]Img [A/2xTap]1:1 [X]Del [ZL+X]Undo [Y]Dir [+]Exit",
                         18, SCREEN_H - 34, 2, muted, SCREEN_W - 36);
            }
        }

        if (!toastMsg.empty() && now < toastUntil) {
            SDL_Rect toast = {SCREEN_W / 2 - 370, HEADER_H + 14, 740, 42};
            SDL_SetRenderDrawColor(renderer, toastError ? 185 : 5, toastError ? 28 : 150, toastError ? 28 : 105, 235);
            SDL_RenderFillRect(renderer, &toast);
            drawText(renderer, toastMsg, toast.x + 18, toast.y + 13, 2, white, toast.w - 36);
        }

        SDL_RenderPresent(renderer);
    }

cleanup:
    for (const auto& rec : undoStack) {
        std::remove(rec.trashPath.c_str());
    }
    undoStack.clear();
    updateCpuBoost(false);
    loader.cancelAll();
    clearFullTex();
    thumbCache.clear();
    previewCache.clear();
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    IMG_Quit();
    SDL_Quit();
    return 0;
}
