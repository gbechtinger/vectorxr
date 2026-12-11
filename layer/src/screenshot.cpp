#include <windows.h>
#include <d3d11_4.h>
#include <d3dcommon.h>
#include <dxgi1_2.h>
#include <shlobj.h>
#include <wincodec.h>
#include <wrl/client.h>

#include "depthxr/screenshot.h"

#include "depthxr/atomic_file.h"
#include "depthxr/config_path.h"
#include "depthxr/logger.h"
#include "mvcapture/shared.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <new>
#include <system_error>

namespace depthxr {
using Microsoft::WRL::ComPtr;
namespace {

std::string Failure(const char* operation, HRESULT result) {
    char code[16];
    sprintf_s(code, "0x%08lX", static_cast<unsigned long>(result));
    return std::string(operation) + " failed (" + code + ")";
}

std::filesystem::path Utf8Path(const std::string& text) {
    if (text.empty()) return {};
    const int length = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring wide(static_cast<std::size_t>(std::max(length, 0)), L'\0');
    if (length > 0) MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(), length);
    return std::filesystem::path(wide);
}

} // namespace

std::vector<ScreenshotEye> SelectScreenshotEyes(std::uint32_t view_count, ScreenshotEyes eyes) {
    std::vector<ScreenshotEye> selected;
    if (view_count == 0) return selected;
    if (view_count == 1) {
        selected.push_back({0, 'L'});
        return selected;
    }
    if (eyes != ScreenshotEyes::Right) selected.push_back({0, 'L'});
    if (eyes != ScreenshotEyes::Left) selected.push_back({1, 'R'});
    return selected;
}

ScreenshotTime ScreenshotLocalTime() {
    SYSTEMTIME now{};
    GetLocalTime(&now);
    return {now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond, now.wMilliseconds};
}

std::string ScreenshotExeStem(const std::string& exe_name) {
    std::string stem = exe_name;
    // Its last path component, without one extension.
    if (const auto slash = stem.find_last_of("\\/"); slash != std::string::npos) stem.erase(0, slash + 1);
    if (const auto dot = stem.find_last_of('.'); dot != std::string::npos && dot > 0) stem.erase(dot);
    for (char& c : stem) {
        const auto u = static_cast<unsigned char>(c);
        if (u < 0x20 || c == '<' || c == '>' || c == ':' || c == '"' || c == '/' || c == '\\' || c == '|' || c == '?' ||
            c == '*') {
            c = '_';
        }
    }
    while (!stem.empty() && (stem.back() == ' ' || stem.back() == '.')) stem.pop_back();
    while (!stem.empty() && stem.front() == ' ') stem.erase(stem.begin());
    return stem.empty() ? std::string("game") : stem;
}

std::string ScreenshotFileName(const std::string& exe_name, const ScreenshotTime& time, char eye) {
    char stamp[40];
    sprintf_s(stamp, "_%04d%02d%02d_%02d%02d%02d_%03d_%c.png", time.year, time.month, time.day, time.hour, time.minute,
              time.second, time.millisecond, eye);
    return ScreenshotExeStem(exe_name) + stamp;
}

std::filesystem::path ScreenshotFolder(const std::string& custom_folder, const std::string& exe_name,
                                       const std::filesystem::path& pictures,
                                       const std::filesystem::path& local_app_data) {
    std::filesystem::path root = Utf8Path(custom_folder);
    if (!ScreenshotFolderIsCustom(custom_folder)) {
        root = !pictures.empty() ? pictures / L"VectorXR" : local_app_data / L"VectorXR" / L"screenshots";
    }
    return root / Utf8Path(ScreenshotExeStem(exe_name));
}

bool ScreenshotFolderIsCustom(const std::string& custom_folder) {
    return Utf8Path(custom_folder).is_absolute();
}

std::filesystem::path PicturesFolder() {
    // shell32.dll is loaded with the first screenshot, not with the layer:
    // a game that takes none never gets it from here.
    using KnownFolder = HRESULT(WINAPI*)(REFKNOWNFOLDERID, DWORD, HANDLE, PWSTR*);
    static const KnownFolder known_folder = [] {
        const HMODULE shell = LoadLibraryExW(L"shell32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        return shell ? reinterpret_cast<KnownFolder>(GetProcAddress(shell, "SHGetKnownFolderPath")) : nullptr;
    }();
    PWSTR folder = nullptr;
    std::filesystem::path path;
    if (known_folder && SUCCEEDED(known_folder(FOLDERID_Pictures, KF_FLAG_DEFAULT, nullptr, &folder)) && folder) {
        path = folder;
    }
    if (folder) CoTaskMemFree(folder);
    if (path.empty()) {
        const std::filesystem::path profile = EnvironmentPath(L"USERPROFILE");
        if (!profile.empty()) path = profile / L"Pictures";
    }
    return path;
}

bool WritePng(const std::filesystem::path& path, const std::uint8_t* rgba, std::uint32_t width, std::uint32_t height,
              std::string& error) {
    if (!rgba || width == 0 || height == 0) {
        error = "No pixels to write";
        return false;
    }
    std::error_code created;
    std::filesystem::create_directories(path.parent_path(), created);
    if (created) {
        error = "Creating " + PathToUtf8(path.parent_path()) + " failed: " + created.message();
        return false;
    }
    const std::filesystem::path temporary = UniqueTemporaryPath(path);
    const auto fail = [&](const char* operation, HRESULT result) {
        error = Failure(operation, result);
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        return false;
    };
    {
        ComPtr<IWICImagingFactory> factory;
        HRESULT result = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
        if (FAILED(result)) return fail("Creating the imaging factory", result);
        ComPtr<IWICStream> stream;
        result = factory->CreateStream(&stream);
        if (SUCCEEDED(result)) result = stream->InitializeFromFilename(temporary.c_str(), GENERIC_WRITE);
        if (FAILED(result)) return fail("Opening the file", result);
        ComPtr<IWICBitmapEncoder> encoder;
        result = factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder);
        if (SUCCEEDED(result)) result = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
        if (FAILED(result)) return fail("Creating the PNG encoder", result);
        ComPtr<IWICBitmapFrameEncode> frame;
        result = encoder->CreateNewFrame(&frame, nullptr);
        if (SUCCEEDED(result)) result = frame->Initialize(nullptr);
        if (SUCCEEDED(result)) result = frame->SetSize(width, height);
        WICPixelFormatGUID format = GUID_WICPixelFormat24bppBGR;
        if (SUCCEEDED(result)) result = frame->SetPixelFormat(&format);
        if (FAILED(result)) return fail("Starting the PNG frame", result);
        // The encoder may answer with another format than the one asked for.
        const bool bgr24 = IsEqualGUID(format, GUID_WICPixelFormat24bppBGR);
        const bool bgra32 = IsEqualGUID(format, GUID_WICPixelFormat32bppBGRA);
        const bool rgba32 = IsEqualGUID(format, GUID_WICPixelFormat32bppRGBA);
        if (!bgr24 && !bgra32 && !rgba32) return fail("Choosing the PNG pixel format", E_FAIL);
        const std::uint32_t bytes = bgr24 ? 3 : 4;
        const std::uint32_t stride = width * bytes;
        const std::uint32_t rows = std::clamp<std::uint32_t>((4u << 20) / stride, 1, height);
        std::vector<std::uint8_t> band(static_cast<std::size_t>(stride) * rows);
        for (std::uint32_t y = 0; y < height; y += rows) {
            const std::uint32_t count = std::min(rows, height - y);
            const std::uint8_t* in = rgba + static_cast<std::size_t>(y) * width * 4;
            std::uint8_t* out = band.data();
            for (std::size_t i = 0, n = static_cast<std::size_t>(count) * width; i < n; ++i, in += 4, out += bytes) {
                if (rgba32) {
                    out[0] = in[0];
                    out[1] = in[1];
                    out[2] = in[2];
                    out[3] = 255;
                } else {
                    out[0] = in[2];
                    out[1] = in[1];
                    out[2] = in[0];
                    if (bgra32) out[3] = 255;
                }
            }
            result = frame->WritePixels(count, stride, stride * count, band.data());
            if (FAILED(result)) return fail("Writing the PNG's pixels", result);
        }
        result = frame->Commit();
        if (SUCCEEDED(result)) result = encoder->Commit();
        if (FAILED(result)) return fail("Finishing the PNG", result);
    }
    std::uint32_t code = 0;
    if (!ReplaceFileAtomically(temporary, path, &code)) {
        error = "Moving the finished file to " + PathToUtf8(path) + " failed (error " + std::to_string(code) + ")";
        return false;
    }
    return true;
}

bool ReadPng(const std::filesystem::path& path, std::vector<std::uint8_t>& rgba, std::uint32_t& width,
             std::uint32_t& height, std::string& error, std::uint32_t max_side) {
    ComPtr<IWICImagingFactory> factory;
    HRESULT result = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    ComPtr<IWICBitmapDecoder> decoder;
    if (SUCCEEDED(result)) {
        result = factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand,
                                                    &decoder);
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    if (SUCCEEDED(result)) result = decoder->GetFrame(0, &frame);
    // The frame's size, from its header: before a pixel of it is decoded.
    UINT w = 0, h = 0;
    if (SUCCEEDED(result)) result = frame->GetSize(&w, &h);
    if (FAILED(result)) {
        error = Failure("Reading the PNG", result);
        return false;
    }
    if (w == 0 || h == 0 || w > kMaxPngSide || h > kMaxPngSide ||
        static_cast<std::uint64_t>(w) * h > kMaxPngPixels) {
        error = "The PNG is " + std::to_string(w) + "x" + std::to_string(h) + ": larger than " +
                std::to_string(kMaxPngSide) + " a side or " + std::to_string(kMaxPngPixels >> 20) +
                " megapixels, or empty";
        return false;
    }
    // A converter object, not WICConvertBitmapSource: the layer imports
    // nothing from windowscodecs.dll (it loads with the first screenshot).
    const bool shrink = max_side > 0 && (w > max_side || h > max_side);
    ComPtr<IWICFormatConverter> converted;
    result = factory->CreateFormatConverter(&converted);
    if (SUCCEEDED(result)) {
        // Shrunk while it is decoded (WIC pulls the rows through the scaler:
        // the picture is never held whole): premultiplied, so a transparent
        // texel's colour does not bleed into its neighbours.
        result = converted->Initialize(frame.Get(),
                                       shrink ? GUID_WICPixelFormat32bppPBGRA : GUID_WICPixelFormat32bppRGBA,
                                       WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom);
    }
    ComPtr<IWICBitmapSource> source = converted;
    if (SUCCEEDED(result) && shrink) {
        const double scale = std::min(static_cast<double>(max_side) / w, static_cast<double>(max_side) / h);
        const UINT scaled_w = std::max<UINT>(1, static_cast<UINT>(w * scale));
        const UINT scaled_h = std::max<UINT>(1, static_cast<UINT>(h * scale));
        ComPtr<IWICBitmapScaler> scaler;
        result = factory->CreateBitmapScaler(&scaler);
        if (SUCCEEDED(result)) {
            result = scaler->Initialize(converted.Get(), scaled_w, scaled_h, WICBitmapInterpolationModeFant);
        }
        if (SUCCEEDED(result)) {
            source = scaler;
            w = scaled_w;
            h = scaled_h;
        }
    }
    if (SUCCEEDED(result)) {
        try {
            rgba.resize(static_cast<std::size_t>(w) * h * 4);
        } catch (const std::bad_alloc&) {
            error = "Not enough memory for the PNG";
            return false;
        }
        result = source->CopyPixels(nullptr, w * 4, static_cast<UINT>(rgba.size()), rgba.data());
    }
    if (FAILED(result)) {
        error = Failure("Reading the PNG", result);
        return false;
    }
    if (shrink) {
        // Premultiplied BGRA back to straight RGBA.
        for (std::size_t i = 0; i + 3 < rgba.size(); i += 4) {
            const std::uint32_t alpha = rgba[i + 3];
            const auto straight = [alpha](std::uint8_t value) {
                return alpha ? static_cast<std::uint8_t>(std::min<std::uint32_t>(255, (value * 255u + alpha / 2) / alpha))
                             : std::uint8_t{0};
            };
            const std::uint8_t blue = straight(rgba[i]), green = straight(rgba[i + 1]), red = straight(rgba[i + 2]);
            rgba[i] = red;
            rgba[i + 1] = green;
            rgba[i + 2] = blue;
        }
    }
    width = w;
    height = h;
    return true;
}

ScreenshotCapture::ScreenshotCapture() = default;

ScreenshotCapture::~ScreenshotCapture() {
    {
        std::scoped_lock lock(mutex_);
        stop_ = true;
        jobs_.clear();
    }
    wake_.notify_all();
    for (std::thread& worker : workers_) {
        if (worker.joinable()) worker.join();
    }
}

bool ScreenshotCapture::Busy() const {
    return in_flight_.load(std::memory_order_acquire) != 0;
}

std::uint64_t ScreenshotCapture::PixelBytes(SubmittedImageApi api, const std::vector<SubmittedView>& views,
                                            const std::vector<ScreenshotEye>& eyes) {
    std::uint64_t bytes = 0;
    for (const ScreenshotEye& eye : eyes) {
        if (eye.view_index >= views.size()) continue;
        if (eye.composed) {
            // Drawn into an 8-bit picture first.
            bytes += static_cast<std::uint64_t>(eye.width) * eye.height * 4;
            continue;
        }
        const SubmittedView& view = views[eye.view_index];
        const std::uint32_t texel = ClassifyFormat(api, view.format).bytes_per_pixel;
        bytes += static_cast<std::uint64_t>(std::max(view.rect.extent.width, 0)) *
                 static_cast<std::uint64_t>(std::max(view.rect.extent.height, 0)) * (texel ? texel : 4);
    }
    return bytes;
}

bool ScreenshotCapture::Room(std::uint64_t pixel_bytes) const {
    const std::size_t in_flight = in_flight_.load(std::memory_order_acquire);
    // A first press is taken whatever its size.
    if (in_flight == 0) return true;
    return in_flight < kMaxScreenshotPresses &&
           pending_bytes_.load(std::memory_order_acquire) + pixel_bytes <= kMaxScreenshotPendingBytes;
}

void ScreenshotCapture::StartWorker() {
    workers_.emplace_back([this] { WorkerLoop(); });
}

bool ScreenshotCapture::EnsureWorkers(std::string& error) {
    // On the thread that ends the game's frames, inside its xrEndFrame: a
    // thread Windows will not start is a refused press, not an exception in
    // the game. One worker is enough to save a press; a second that cannot
    // be started is tried for again with the next press.
    while (workers_.size() < std::min(worker_limit_, kScreenshotWorkers)) {
        std::string problem;
        try {
            StartWorker();
            continue;
        } catch (const std::exception& failure) {
            problem = std::string("the thread that saves screenshots could not be started (") + failure.what() + ")";
        } catch (...) {
            problem = "the thread that saves screenshots could not be started";
        }
        if (workers_.empty()) {
            error = problem;
            return false;
        }
        break;
    }
    return true;
}

ScreenshotCapture::Press* ScreenshotCapture::FindPressLocked(std::uint64_t number) {
    for (Press& press : presses_) {
        if (press.number == number) return &press;
    }
    return nullptr;
}

void ScreenshotCapture::EndTicketLocked(SubmittedImageGpu* gpu, Shot& shot) {
    if (shot.stage == Shot::Stage::kDone) return;
    if (gpu) gpu->Finish(shot.ticket);
    shot.stage = Shot::Stage::kDone;
    pending_bytes_.fetch_sub(shot.bytes, std::memory_order_acq_rel);
    shot.bytes = 0;
}

bool ScreenshotCapture::Begin(SubmittedImageGpu& gpu, const std::vector<SubmittedView>& views,
                              const std::vector<ScreenshotEye>& eyes, const std::filesystem::path& folder,
                              const std::string& exe_name, std::string& error, std::uint64_t* press) {
    return Begin(gpu, views, eyes, ScreenshotFolderSource([folder] { return folder; }), exe_name, error, press);
}

bool ScreenshotCapture::Begin(SubmittedImageGpu& gpu, const std::vector<SubmittedView>& views,
                              const std::vector<ScreenshotEye>& eyes, ScreenshotFolderSource folder,
                              const std::string& exe_name, std::string& error, std::uint64_t* press) {
    std::scoped_lock lock(mutex_);
    if (!Room(PixelBytes(gpu.Api(), views, eyes))) {
        error = presses_.size() == 1 ? "the last screenshot is still being saved"
                                     : "the last " + std::to_string(presses_.size()) + " screenshots are still being saved";
        return false;
    }
    if (eyes.empty()) {
        error = "the frame has no view to save";
        return false;
    }
    if (!folder) {
        error = "there is no folder to save to";
        return false;
    }
    // Before anything is read back for it.
    if (!EnsureWorkers(error)) {
        return false;
    }
    const ScreenshotTime time = ScreenshotLocalTime();
    std::vector<Shot> shots;
    for (const ScreenshotEye& eye : eyes) {
        if (eye.view_index >= views.size()) {
            error = "the frame has no view " + std::to_string(eye.view_index);
            break;
        }
        if (!views[eye.view_index].resolved) {
            error = "view " + std::to_string(eye.view_index) + ": " + views[eye.view_index].problem;
            break;
        }
        if (eye.composed && !eye.focus.view.resolved) {
            error = "view " + std::to_string(eye.view_index) + "'s focus view: " + eye.focus.view.problem;
            break;
        }
        Shot shot;
        shot.ticket = eye.composed ? gpu.ReadbackComposed(views[eye.view_index], eye.focus, eye.width, eye.height, error)
                                   : gpu.Readback(views[eye.view_index], error);
        if (shot.ticket == 0) {
            error = "view " + std::to_string(eye.view_index) + ": " + error;
            break;
        }
        shot.file_name = ScreenshotFileName(exe_name, time, eye.letter);
        shot.bytes = PixelBytes(gpu.Api(), views, {eye});
        shots.push_back(std::move(shot));
    }
    if (shots.size() != eyes.size()) {
        for (const Shot& shot : shots) gpu.Finish(shot.ticket);
        return false;
    }
    Press taken;
    taken.number = ++last_press_;
    taken.result.press = taken.number;
    for (const Shot& shot : shots) pending_bytes_.fetch_add(shot.bytes, std::memory_order_acq_rel);
    taken.shots = std::move(shots);
    taken.folder = std::make_shared<Folder>();
    taken.folder->source = std::move(folder);
    if (press) *press = taken.number;
    presses_.push_back(std::move(taken));
    in_flight_.store(presses_.size(), std::memory_order_release);
    return true;
}

std::optional<ScreenshotResult> ScreenshotCapture::Poll(SubmittedImageGpu* gpu) {
    // Every frame of every session: nothing in flight costs no lock.
    if (!Busy()) return std::nullopt;
    std::unique_lock lock(mutex_);
    bool queued = false;
    std::optional<ScreenshotResult> ended;
    for (auto press = presses_.begin(); press != presses_.end();) {
        bool tickets_open = false;
        for (std::size_t i = 0; i < press->shots.size(); ++i) {
            Shot& shot = press->shots[i];
            if (shot.stage == Shot::Stage::kReadback) {
                std::string error;
                const ReadbackState state = gpu ? gpu->Poll(shot.ticket, shot.pixels, error) : ReadbackState::kNone;
                if (state == ReadbackState::kReady) {
                    shot.stage = Shot::Stage::kConverting;
                    if (i == 0) {
                        press->result.width = shot.pixels.width;
                        press->result.height = shot.pixels.height;
                    }
                    jobs_.push_back({press->number, i, shot.pixels, shot.file_name, press->folder});
                    queued = true;
                } else if (state != ReadbackState::kPending) {
                    EndTicketLocked(gpu, shot);
                    ++press->written;
                    if (press->result.error.empty()) {
                        press->result.error = error.empty() ? "the readback was lost" : error;
                    }
                }
            } else if (shot.stage == Shot::Stage::kConverted) {
                // The worker has its own copy: the mapped pixels go.
                EndTicketLocked(gpu, shot);
            }
            tickets_open = tickets_open || shot.stage != Shot::Stage::kDone;
        }
        // One outcome a call: the others are told of on the next frames.
        if (ended || tickets_open || press->written < press->shots.size()) {
            ++press;
            continue;
        }
        ended = std::move(press->result);
        ended->saved = ended->error.empty() && !ended->files.empty();
        // Two workers write a press's files side by side: named in the
        // same order whichever finished first (L before R).
        std::sort(ended->files.begin(), ended->files.end());
        press = presses_.erase(press);
    }
    in_flight_.store(presses_.size(), std::memory_order_release);
    if (queued) wake_.notify_all();
    return ended;
}

void ScreenshotCapture::Stop(SubmittedImageGpu* gpu) {
    std::unique_lock lock(mutex_);
    jobs_.clear();
    converted_.wait(lock, [this] { return converting_ == 0; });
    for (Press& press : presses_) {
        for (Shot& shot : press.shots) EndTicketLocked(gpu, shot);
    }
    // What a worker still writes belongs to no press.
    presses_.clear();
    in_flight_.store(0, std::memory_order_release);
    pending_bytes_.store(0, std::memory_order_release);
}

void ScreenshotCapture::WorkerLoop() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    for (;;) {
        Job job;
        {
            std::unique_lock lock(mutex_);
            wake_.wait(lock, [this] { return stop_ || !jobs_.empty(); });
            if (stop_) break;
            job = std::move(jobs_.front());
            jobs_.pop_front();
            ++converting_;
        }
        std::vector<std::uint8_t> rgba;
        std::string error;
        bool ok = true;
        // Nothing thrown here may leave the thread: it would end the game.
        try {
            rgba.resize(static_cast<std::size_t>(job.pixels.width) * job.pixels.height * 4);
            if (!ConvertToRgba8(job.pixels, rgba.data())) {
                ok = false;
                error = "The image's format cannot be saved";
            }
        } catch (const std::bad_alloc&) {
            ok = false;
            error = "Not enough memory for the image";
        } catch (const std::exception& failure) {
            ok = false;
            error = std::string("Converting the image failed (") + failure.what() + ")";
        } catch (...) {
            ok = false;
            error = "Converting the image failed";
        }
        {
            std::scoped_lock lock(mutex_);
            --converting_;
            if (Press* press = FindPressLocked(job.press); press && job.shot < press->shots.size()) {
                press->shots[job.shot].stage = Shot::Stage::kConverted;
            }
        }
        converted_.notify_all();
        if (ok && FAILED(com)) {
            ok = false;
            error = Failure("Starting COM for the PNG encoder", com);
        }
        std::filesystem::path path;
        try {
            {
                // The folder of the press, asked for here (Windows may take
                // its time to name the Pictures folder), once for its files.
                std::scoped_lock folder_lock(job.folder->mutex);
                if (!job.folder->asked) {
                    job.folder->asked = true;
                    job.folder->path = job.folder->source();
                }
                if (!job.folder->path.empty()) path = job.folder->path / Utf8Path(job.file_name);
            }
            if (ok && path.empty()) {
                ok = false;
                error = "There is no folder to save to";
            }
            if (ok) {
                ok = (png_writer_ ? png_writer_ : &WritePng)(path, rgba.data(), job.pixels.width, job.pixels.height,
                                                             error);
            }
        } catch (const std::bad_alloc&) {
            ok = false;
            error = "Not enough memory to write the PNG";
        } catch (const std::exception& failure) {
            ok = false;
            error = std::string("Writing the PNG failed (") + failure.what() + ")";
        } catch (...) {
            ok = false;
            error = "Writing the PNG failed";
        }
        std::scoped_lock lock(mutex_);
        if (Press* press = FindPressLocked(job.press)) {
            ++press->written;
            if (ok) {
                press->result.files.push_back(path);
            } else if (press->result.error.empty()) {
                press->result.error = error;
            }
        }
    }
    if (SUCCEEDED(com)) CoUninitialize();
}

// ------------------------------------------------------------ game depth
// The depth beside a screenshot (CaptureScreenshotGameDepth): the capture
// DLL's shared DLSS depth, read back and written by one worker thread per
// press. Nothing here touches ScreenshotCapture or its PNGs: a press whose
// depth cannot be had only loses these files.

namespace {

struct GameDepthEye {
    ScreenshotDepthEye request;
    std::uint32_t slot{0};
    mvcapture::SlotInfo at_press{};
    mvcapture::SlotInfo saved_info{};
    bool have_saved_info{false};
    std::string file_name; // `<stem>_<time>_<eye>_depth.raw`
    bool saved{false};
    std::string error;
    std::uint32_t format{0};
    std::uint32_t texture_width{0};
    std::uint32_t texture_height{0};
    std::uint32_t saved_x{0};
    std::uint32_t saved_y{0};
    std::uint32_t saved_width{0};
    std::uint32_t saved_height{0};
    // Phase 1's pinned copy of the press frame (the ring may turn after it).
    ComPtr<ID3D11Texture2D> staging;
};

mvcapture::Reader& GameDepthReader() {
    static mvcapture::Reader reader;
    return reader;
}

// VECTORXR_SCREENSHOT_DEPTH_SWAP=1: the DLL's slots run R then L (the saved
// files name the slot they came from either way).
bool GameDepthSlotsSwapped() {
    static const bool swapped = [] {
        const char* value = std::getenv("VECTORXR_SCREENSHOT_DEPTH_SWAP");
        return value && std::string(value) == "1";
    }();
    return swapped;
}

std::atomic<int> game_depth_running_{0};

// One Direct3D 11 device on the capture DLL's adapter, made on the first
// depth save and kept: the shared textures are that device's already, so
// they open here by their NT handles (same process, no duplication).
struct GameDepthDevice {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11Device1> device1;
    ComPtr<ID3D11Device5> device5;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11Fence> fence;
    std::uint64_t fence_handle{0};
};

bool EnsureGameDepthDevice(GameDepthDevice& out, std::string& error) {
    if (out.device) return true;
    const mvcapture::Block* block = GameDepthReader().Get();
    if (!block) {
        error = "the capture DLL's block is not open";
        return false;
    }
    const LUID wanted{block->adapter_luid_low, block->adapter_luid_high};
    ComPtr<IDXGIFactory1> factory;
    HRESULT result = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    ComPtr<IDXGIAdapter> adapter;
    for (UINT index = 0; SUCCEEDED(result) && !adapter; ++index) {
        ComPtr<IDXGIAdapter> candidate;
        result = factory->EnumAdapters(index, &candidate);
        if (FAILED(result)) break;
        DXGI_ADAPTER_DESC desc{};
        if (SUCCEEDED(candidate->GetDesc(&desc)) && desc.AdapterLuid.LowPart == wanted.LowPart &&
            desc.AdapterLuid.HighPart == wanted.HighPart) {
            adapter = candidate;
        }
    }
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    D3D_FEATURE_LEVEL level{};
    // With an explicit adapter the driver type is UNKNOWN (HARDWARE there
    // is E_INVALIDARG); without one, HARDWARE picks the default adapter.
    result = adapter ? D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0,
                                         D3D11_SDK_VERSION, &device, &level, &context)
                     : D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                                         D3D11_SDK_VERSION, &device, &level, &context);
    if (FAILED(result)) {
        error = Failure("Creating the device for the game depth", result);
        return false;
    }
    out.device = device;
    out.context = context;
    device.As(&out.device1);
    device.As(&out.device5);
    return out.device1 != nullptr;
}

// The shared fence, opened once per capture DLL device.
ComPtr<ID3D11Fence> GameDepthFence(GameDepthDevice& device, std::uint64_t handle) {
    if (!device.device5 || !handle) return nullptr;
    if (device.fence && device.fence_handle == handle) return device.fence;
    ComPtr<ID3D11Fence> fence;
    if (SUCCEEDED(device.device5->OpenSharedFence(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(handle)),
                                                  IID_PPV_ARGS(&fence)))) {
        device.fence = fence;
        device.fence_handle = handle;
    }
    return device.fence;
}

std::string JsonEscape(const std::string& text) {
    std::string out;
    out.reserve(text.size() + 8);
    for (const char c : text) {
        if (c == '\\' || c == '"') {
            out += '\\';
            out += c;
        } else if (static_cast<unsigned char>(c) < 0x20) {
            char code[8];
            sprintf_s(code, "\\u%04x", static_cast<unsigned char>(c));
            out += code;
        } else {
            out += c;
        }
    }
    return out;
}

std::string JsonFloat(float value) {
    if (!std::isfinite(value)) return "null";
    char text[32];
    sprintf_s(text, "%.9g", static_cast<double>(value));
    return text;
}

void SaveScreenshotGameDepth(std::vector<GameDepthEye> eyes, XrTime display_time, std::string json_name,
                             ScreenshotFolderSource folder, Logger* logger) {
    struct Running {
        ~Running() { game_depth_running_.fetch_sub(1, std::memory_order_acq_rel); }
    } running;
    const auto note = [&](bool failed, const std::string& line) {
        if (!logger) return;
        if (failed) {
            logger->Error(line);
        } else {
            logger->Info(line);
        }
    };
    try {
        const std::filesystem::path folder_path = folder ? folder() : std::filesystem::path{};
        if (folder_path.empty()) {
            note(true, "Screenshot game depth not captured: there is no folder to save to");
            return;
        }
        std::error_code created;
        std::filesystem::create_directories(folder_path, created);
        mvcapture::Reader& reader = GameDepthReader();
        static GameDepthDevice device;
        static std::mutex device_mutex;
        ComPtr<ID3D11Fence> fence;
        {
            std::scoped_lock lock(device_mutex);
            std::string error;
            if (!EnsureGameDepthDevice(device, error)) {
                for (GameDepthEye& eye : eyes) eye.error = error;
                note(true, "Screenshot game depth not captured: " + error);
                return;
            }
            const mvcapture::Block* block = reader.Get();
            fence = block ? GameDepthFence(device, block->fence_handle) : nullptr;
        }
        // One immediate context, used by one save at a time. Held for both
        // phases: pinning every eye (phase 1) must not wait on another save.
        std::scoped_lock device_lock(device_mutex);
        // Phase 1: copy each eye's press frame into our own staging texture,
        // back to back, so the ring may turn freely once queued. (Reading
        // and writing one eye fully before the next let the second eye's
        // frame be overwritten: three evaluations of a slot reuse its ring.)
        for (GameDepthEye& eye : eyes) {
            // The press's own evaluation (snapshotted in
            // CaptureScreenshotGameDepth), never a newer one: the PNGs and
            // the depth must be the same frame.
            const mvcapture::SlotInfo info = eye.at_press;
            eye.saved_info = info;
            eye.have_saved_info = true;
            const auto fail = [&](const std::string& why) { eye.error = why; };
            if (info.ring_index >= mvcapture::kRing) {
                fail("the capture slot names no ring");
                continue;
            }
            const std::uint64_t handle = info.depth_handle[info.ring_index];
            if (!handle) {
                fail("the capture slot holds no depth texture");
                continue;
            }
            if (fence && info.fence_value != 0) {
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
                while (fence->GetCompletedValue() < info.fence_value && std::chrono::steady_clock::now() < deadline) {
                    Sleep(1);
                }
                if (fence->GetCompletedValue() < info.fence_value) {
                    fail("the capture DLL's copy did not finish in time");
                    continue;
                }
            }
            // Same ring again means the press's frame was overwritten while
            // this save queued: say so instead of saving a newer frame under
            // the press's name.
            mvcapture::SlotInfo fresh{};
            if (reader.ReadSlot(eye.slot, fresh) &&
                fresh.frame_seq >= info.frame_seq + mvcapture::kRing) {
                fail("the depth frame was overwritten before it could be read");
                continue;
            }
            ComPtr<ID3D11Texture2D> texture;
            HRESULT result = device.device1->OpenSharedResource1(
                reinterpret_cast<HANDLE>(static_cast<uintptr_t>(handle)), IID_PPV_ARGS(&texture));
            if (FAILED(result)) {
                fail(Failure("Opening the shared depth texture", result));
                continue;
            }
            D3D11_TEXTURE2D_DESC desc{};
            texture->GetDesc(&desc);
            eye.format = desc.Format;
            eye.texture_width = desc.Width;
            eye.texture_height = desc.Height;
            if (desc.Format != DXGI_FORMAT_R32_FLOAT) {
                fail("the depth texture's format " + std::to_string(desc.Format) + " is not R32_FLOAT");
                continue;
            }
            if (desc.ArraySize != 1 || desc.SampleDesc.Count != 1) {
                fail("the depth texture is an array or multisampled");
                continue;
            }
            std::uint32_t x = info.depth_base_x;
            std::uint32_t y = info.depth_base_y;
            std::uint32_t width = info.render_width;
            std::uint32_t height = info.render_height;
            if (width == 0 || height == 0) {
                x = 0;
                y = 0;
                width = desc.Width;
                height = desc.Height;
            }
            if (x >= desc.Width || y >= desc.Height) {
                fail("the depth render subrect is outside its texture");
                continue;
            }
            width = std::min(width, desc.Width - x);
            height = std::min(height, desc.Height - y);
            D3D11_TEXTURE2D_DESC staging = desc;
            staging.MipLevels = 1;
            staging.ArraySize = 1;
            staging.SampleDesc = {1, 0};
            staging.Usage = D3D11_USAGE_STAGING;
            staging.BindFlags = 0;
            staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            staging.MiscFlags = 0;
            result = device.device->CreateTexture2D(&staging, nullptr, &eye.staging);
            if (FAILED(result)) {
                fail(Failure("Creating the depth staging texture", result));
                continue;
            }
            device.context->CopyResource(eye.staging.Get(), texture.Get());
            eye.saved_x = x;
            eye.saved_y = y;
            eye.saved_width = width;
            eye.saved_height = height;
        }
        // Phase 2: read the pinned copies back and write the files.
        for (GameDepthEye& eye : eyes) {
            if (!eye.staging) continue;
            const auto fail = [&](const std::string& why) {
                eye.error = why;
                eye.saved_width = 0;
                eye.saved_height = 0;
            };
            const std::uint32_t x = eye.saved_x;
            const std::uint32_t y = eye.saved_y;
            const std::uint32_t width = eye.saved_width;
            const std::uint32_t height = eye.saved_height;
            D3D11_MAPPED_SUBRESOURCE map{};
            HRESULT result = device.context->Map(eye.staging.Get(), 0, D3D11_MAP_READ, 0, &map);
            if (FAILED(result)) {
                fail(Failure("Mapping the depth staging texture", result));
                continue;
            }
            const std::filesystem::path path = folder_path / Utf8Path(eye.file_name);
            const std::filesystem::path temporary = UniqueTemporaryPath(path);
            bool wrote = false;
            {
                std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
                const auto* rows = static_cast<const std::uint8_t*>(map.pData);
                for (std::uint32_t row = 0; out && row < height; ++row) {
                    const std::uint8_t* line = rows + static_cast<std::size_t>(y + row) * map.RowPitch +
                                               static_cast<std::size_t>(x) * sizeof(float);
                    out.write(reinterpret_cast<const char*>(line), static_cast<std::streamsize>(width * sizeof(float)));
                }
                out.close();
                wrote = static_cast<bool>(out);
            }
            device.context->Unmap(eye.staging.Get(), 0);
            if (!wrote) {
                std::error_code ignored;
                std::filesystem::remove(temporary, ignored);
                fail("Writing the depth file failed");
                continue;
            }
            std::uint32_t code = 0;
            if (!ReplaceFileAtomically(temporary, path, &code)) {
                fail("Moving the finished depth file to " + PathToUtf8(path) + " failed (error " +
                     std::to_string(code) + ")");
                continue;
            }
            eye.saved = true;
        }
        // The sidecar: what each raw file is, so it can be paired with its
        // PNG and read (reversed-Z and near/far are the game's, unknown here).
        std::string json = "{\n  \"format_version\": 1,\n  \"source\": \"mvcapture\",\n  \"display_time\": " +
                           std::to_string(display_time) + ",\n  \"eyes\": [";
        std::string files;
        std::string first_error;
        for (std::size_t eye_index = 0; eye_index < eyes.size(); ++eye_index) {
            const GameDepthEye& eye = eyes[eye_index];
            const mvcapture::SlotInfo& info = eye.have_saved_info ? eye.saved_info : eye.at_press;
            const ScreenshotDepthCamera& camera = eye.request.camera;
            const XrPosef& pose = camera.pose;
            const XrFovf& fov = camera.fov;
            if (eye.saved) {
                files += (files.empty() ? "" : ", ") + PathToUtf8(folder_path / Utf8Path(eye.file_name));
            } else if (first_error.empty()) {
                first_error = eye.error;
            }
            json += std::string(eye_index == 0 ? "" : ",") +
                    "\n    {\"eye\": \"" + std::string(1, eye.request.eye.letter) +
                    "\", \"view_index\": " + std::to_string(eye.request.eye.view_index) +
                    ", \"slot\": " + std::to_string(eye.slot) + ", \"ring\": " + std::to_string(info.ring_index) +
                    ", \"frame_seq_at_press\": " + std::to_string(eye.at_press.frame_seq) +
                    ", \"frame_seq_saved\": " + std::to_string(info.frame_seq) +
                    ", \"fence_value\": " + std::to_string(info.fence_value) +
                    ", \"generation\": " + std::to_string(info.generation) +
                    ", \"depth_format_dxgi\": " + std::to_string(eye.format ? eye.format : info.depth_format) +
                    ", \"depth_converted\": " + (info.depth_converted ? "true" : "false") +
                    ", \"texture_width\": " + std::to_string(eye.texture_width) +
                    ", \"texture_height\": " + std::to_string(eye.texture_height) +
                    ", \"saved_x\": " + std::to_string(eye.saved_x) + ", \"saved_y\": " + std::to_string(eye.saved_y) +
                    ", \"width\": " + std::to_string(eye.saved_width) +
                    ", \"height\": " + std::to_string(eye.saved_height) +
                    ", \"render_width\": " + std::to_string(info.render_width) +
                    ", \"render_height\": " + std::to_string(info.render_height) +
                    ", \"depth_base_x\": " + std::to_string(info.depth_base_x) +
                    ", \"depth_base_y\": " + std::to_string(info.depth_base_y) +
                    ", \"jitter_x\": " + JsonFloat(info.jitter_x) + ", \"jitter_y\": " + JsonFloat(info.jitter_y) +
                    ", \"reset\": " + (info.reset ? "true" : "false") +
                    ", \"camera\": {\"pose\": {\"orientation\": [" + JsonFloat(pose.orientation.x) + ", " +
                    JsonFloat(pose.orientation.y) + ", " + JsonFloat(pose.orientation.z) + ", " +
                    JsonFloat(pose.orientation.w) + "], \"position\": [" + JsonFloat(pose.position.x) + ", " +
                    JsonFloat(pose.position.y) + ", " + JsonFloat(pose.position.z) +
                    "]}, \"fov\": {\"angle_left\": " + JsonFloat(fov.angleLeft) +
                    ", \"angle_right\": " + JsonFloat(fov.angleRight) + ", \"angle_up\": " + JsonFloat(fov.angleUp) +
                    ", \"angle_down\": " + JsonFloat(fov.angleDown) +
                    "}}, \"file\": \"" + JsonEscape(eye.file_name) + "\", \"saved\": " + (eye.saved ? "true" : "false") +
                    ", \"error\": \"" + JsonEscape(eye.error) + "\"}";
        }
        json += "\n  ]\n}\n";
        const std::filesystem::path json_path = folder_path / Utf8Path(json_name);
        const std::filesystem::path json_temporary = UniqueTemporaryPath(json_path);
        bool wrote_json = false;
        {
            std::ofstream out(json_temporary, std::ios::binary | std::ios::trunc);
            out << json;
            out.close();
            wrote_json = static_cast<bool>(out);
        }
        std::uint32_t code = 0;
        if (wrote_json && ReplaceFileAtomically(json_temporary, json_path, &code)) {
            files += (files.empty() ? "" : ", ") + PathToUtf8(json_path);
        }
        if (!files.empty()) {
            note(false, "Screenshot game depth saved: " + files +
                            (first_error.empty() ? "" : " (one eye failed: " + first_error + ")"));
        } else {
            note(true, "Screenshot game depth not captured: " + first_error);
        }
    } catch (...) {
        note(true, "Screenshot game depth not captured: saving the depth failed");
    }
}

} // namespace

bool CaptureScreenshotGameDepth(const std::vector<ScreenshotDepthEye>& eyes, XrTime display_time,
                                const std::string& exe_name, ScreenshotFolderSource folder, Logger* logger,
                                std::string& error) {
    error.clear();
    if (eyes.empty()) {
        error = "no eye to save depth for";
        return false;
    }
    if (!folder) {
        error = "there is no folder to save to";
        return false;
    }
    mvcapture::Reader& reader = GameDepthReader();
    if (!reader.Get() && !reader.Open()) {
        error = "the mvcapture capture DLL is not loaded";
        return false;
    }
    const ScreenshotTime time = ScreenshotLocalTime();
    std::string named = ScreenshotFileName(exe_name, time, 'L');
    const std::string base = named.size() > 6 ? named.substr(0, named.size() - 6) : named;
    std::vector<GameDepthEye> snapshots;
    for (const ScreenshotDepthEye& request : eyes) {
        std::uint32_t slot = request.eye.view_index;
        if (GameDepthSlotsSwapped() && slot < 2) slot = 1 - slot;
        if (slot >= mvcapture::kMaxSlots) continue;
        mvcapture::SlotInfo info{};
        if (!reader.ReadSlot(slot, info) || info.ring_index >= mvcapture::kRing) continue;
        if (!info.depth_handle[info.ring_index] || !info.depth_format) continue;
        GameDepthEye eye;
        eye.request = request;
        eye.slot = slot;
        eye.at_press = info;
        eye.file_name = base + "_" + std::string(1, request.eye.letter) + "_depth.raw";
        snapshots.push_back(std::move(eye));
    }
    if (snapshots.empty()) {
        error = "the capture DLL exports no depth (VECTORXR_MVCAPTURE_DEPTH=1 in the game?)";
        return false;
    }
    if (game_depth_running_.fetch_add(1, std::memory_order_acq_rel) >= 2) {
        game_depth_running_.fetch_sub(1, std::memory_order_acq_rel);
        error = "a previous game depth save is still running";
        return false;
    }
    const std::string json_name = base + "_depth.json";
    try {
        std::thread([job = std::move(snapshots), display_time, json_name, folder, logger]() mutable {
            SaveScreenshotGameDepth(std::move(job), display_time, json_name, folder, logger);
        }).detach();
    } catch (...) {
        game_depth_running_.fetch_sub(1, std::memory_order_acq_rel);
        error = "could not start the game depth save thread";
        return false;
    }
    return true;
}

} // namespace depthxr
