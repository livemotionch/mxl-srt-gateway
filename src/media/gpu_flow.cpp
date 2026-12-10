#include "media/gpu_flow.hpp"

#include "media/v210.hpp"
#include "util/logging.hpp"

#if SRTGW_WITH_CUDA_CONVERT && SRTGW_WITH_MXL

#include <mxl-gpu/gpu.h>

#include <ffnvcodec/dynlink_loader.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <map>
#include <type_traits>
#include <vector>

#include <dlfcn.h>
#include <unistd.h>

namespace srtgw
{
namespace
{
// libmxl-gpu, loaded at run time: images and builds without it keep GPU_FLOWS off.
struct Api
{
    decltype(&mxlGpuStatusName) statusName = nullptr;
    decltype(&mxlGpuCreateWriter) createWriter = nullptr;
    decltype(&mxlGpuWriterBeginGrain) beginGrain = nullptr;
    decltype(&mxlGpuWriterCommitGrain) commitGrain = nullptr;
    decltype(&mxlGpuWriterGeneration) generation = nullptr;
    decltype(&mxlGpuWriterWantedSlots) writerWantedSlots = nullptr;
    decltype(&mxlGpuWantedSlots) wantedSlots = nullptr;
    decltype(&mxlGpuReleaseWriter) releaseWriter = nullptr;
    decltype(&mxlGpuCreateHostDemandEx) createHostDemand = nullptr;
    decltype(&mxlGpuHostWanted) hostWanted = nullptr;
    decltype(&mxlGpuReleaseHostDemand) releaseHostDemand = nullptr;
    decltype(&mxlGpuCudaUuid) cudaUuid = nullptr;
    decltype(&mxlGpuCudaAllocate) cudaAllocate = nullptr;
    decltype(&mxlGpuCudaFree) cudaFree = nullptr;
    std::string missing;
    bool ok = false;

    Api()
    {
        void* lib = nullptr;
        for (char const* name : {"libmxl-gpu.so.0", "libmxl-gpu.so"})
        {
            if ((lib = dlopen(name, RTLD_NOW | RTLD_LOCAL)) != nullptr)
            {
                break;
            }
        }
        if (lib == nullptr)
        {
            missing = "no_libmxl_gpu";
            return;
        }
        auto load = [&](auto& fn, char const* name) {
            fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(dlsym(lib, name));
            if (fn == nullptr && missing.empty())
            {
                missing = std::string("libmxl_gpu_without_") + name;
            }
        };
        load(statusName, "mxlGpuStatusName");
        load(createWriter, "mxlGpuCreateWriter");
        load(beginGrain, "mxlGpuWriterBeginGrain");
        load(commitGrain, "mxlGpuWriterCommitGrain");
        load(generation, "mxlGpuWriterGeneration");
        load(writerWantedSlots, "mxlGpuWriterWantedSlots");
        load(wantedSlots, "mxlGpuWantedSlots");
        load(releaseWriter, "mxlGpuReleaseWriter");
        load(createHostDemand, "mxlGpuCreateHostDemandEx");
        load(hostWanted, "mxlGpuHostWanted");
        load(releaseHostDemand, "mxlGpuReleaseHostDemand");
        load(cudaUuid, "mxlGpuCudaUuid");
        load(cudaAllocate, "mxlGpuCudaAllocate");
        load(cudaFree, "mxlGpuCudaFree");
        ok = missing.empty();
    }
};

Api const& api()
{
    static Api const loaded;
    return loaded;
}


// The reader side (mxl-encoder), loaded on its own: a gateway with an older libmxl-gpu
// still fills copies.
struct ReaderApi
{
    decltype(&mxlGpuStatusName) statusName = nullptr;
    decltype(&mxlGpuCreateReader) createReader = nullptr;
    decltype(&mxlGpuReaderGetMemory) getMemory = nullptr;
    decltype(&mxlGpuReaderWaitGrain) waitGrain = nullptr;
    decltype(&mxlGpuReaderCheckGrain) checkGrain = nullptr;
    decltype(&mxlGpuReaderWantHost) wantHost = nullptr;
    decltype(&mxlGpuReleaseReader) releaseReader = nullptr;
    decltype(&mxlGpuCudaUuid) cudaUuid = nullptr;
    decltype(&mxlGpuCudaImport) cudaImport = nullptr;
    decltype(&mxlGpuCudaFree) cudaFree = nullptr;
    std::string missing;
    bool ok = false;

    ReaderApi()
    {
        void* lib = nullptr;
        for (char const* name : {"libmxl-gpu.so.0", "libmxl-gpu.so"})
        {
            if ((lib = dlopen(name, RTLD_NOW | RTLD_LOCAL)) != nullptr)
            {
                break;
            }
        }
        if (lib == nullptr)
        {
            missing = "no_libmxl_gpu";
            return;
        }
        auto load = [&](auto& fn, char const* name) {
            fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(dlsym(lib, name));
            if (fn == nullptr && missing.empty())
            {
                missing = std::string("libmxl_gpu_without_") + name;
            }
        };
        load(statusName, "mxlGpuStatusName");
        load(createReader, "mxlGpuCreateReader");
        load(getMemory, "mxlGpuReaderGetMemory");
        load(waitGrain, "mxlGpuReaderWaitGrain");
        load(checkGrain, "mxlGpuReaderCheckGrain");
        load(wantHost, "mxlGpuReaderWantHost");
        load(releaseReader, "mxlGpuReleaseReader");
        load(cudaUuid, "mxlGpuCudaUuid");
        load(cudaImport, "mxlGpuCudaImport");
        load(cudaFree, "mxlGpuCudaFree");
        ok = missing.empty();
    }
};

ReaderApi const& readerApi()
{
    static ReaderApi const loaded;
    return loaded;
}

CudaFunctions* driver()
{
    static CudaFunctions* const loaded = [] {
        CudaFunctions* functions = nullptr;
        return cuda_load_functions(&functions, nullptr) == 0 ? functions : nullptr;
    }();
    return loaded;
}

// Page-locking the host grains (the ffnvcodec loader does not load these): a download into
// pageable memory goes through the driver's staging at about half the link rate.
struct HostRegister
{
    using Register = CUresult (*)(void*, std::size_t, unsigned int);
    using Unregister = CUresult (*)(void*);
    Register reg = nullptr;
    Unregister unreg = nullptr;
};

HostRegister const& hostRegister()
{
    static HostRegister const loaded = [] {
        HostRegister h;
        if (void* lib = dlopen("libcuda.so.1", RTLD_NOW | RTLD_LOCAL))
        {
            h.reg = reinterpret_cast<HostRegister::Register>(dlsym(lib, "cuMemHostRegister_v2"));
            h.unreg = reinterpret_cast<HostRegister::Unregister>(dlsym(lib, "cuMemHostUnregister"));
            if (h.reg == nullptr || h.unreg == nullptr)
            {
                h = HostRegister{};
            }
        }
        return h;
    }();
    return loaded;
}

class Scope
{
public:
    Scope(CudaFunctions* cu, CUcontext context)
        : cu_(cu)
        , ok_(cu != nullptr && context != nullptr && cu->cuCtxPushCurrent(context) == CUDA_SUCCESS)
    {
    }
    ~Scope()
    {
        if (ok_)
        {
            CUcontext dummy = nullptr;
            cu_->cuCtxPopCurrent(&dummy);
        }
    }
    Scope(Scope const&) = delete;
    Scope& operator=(Scope const&) = delete;
    explicit operator bool() const
    {
        return ok_;
    }

private:
    CudaFunctions* cu_;
    bool ok_;
};

// Readers that must not lose frames (a recorder) ask for 15 slots; growing a running ring costs
// its readers about 4 grains, so the copy starts with 16.
constexpr std::uint32_t kSlots = 16;
constexpr std::uint32_t kMaxSlots = 64;
// A core reader counts while it read within this window (its lastReadTime).
constexpr std::uint64_t kHostWindowNs = 200000000;
// Waiting for an agent that fills the copy to let go, on the clock thread: short, tried again.
constexpr std::uint64_t kLockTimeoutNs = 200000000;

double smooth(double average, double sample)
{
    return average == 0 ? sample : average * 0.95 + sample * 0.05;
}

double msSince(std::chrono::steady_clock::time_point start)
{
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}
} // namespace

bool gpuflow::available(std::string* why)
{
    auto const& a = api();
    if (!a.ok)
    {
        if (why != nullptr)
        {
            *why = a.missing;
        }
        return false;
    }
    if (driver() == nullptr || !cudaconvert::available())
    {
        if (why != nullptr)
        {
            *why = "no_cuda";
        }
        return false;
    }
    return true;
}

bool gpuflow::readerAvailable(std::string* why)
{
    auto const& a = readerApi();
    if (!a.ok)
    {
        if (why != nullptr)
        {
            *why = a.missing;
        }
        return false;
    }
    if (driver() == nullptr || !cudaconvert::available())
    {
        if (why != nullptr)
        {
            *why = "no_cuda";
        }
        return false;
    }
    return true;
}

struct GpuFlowReader::Impl
{
    std::string domainPath;
    std::string flowId;
    CUcontext context = nullptr;
    std::uint32_t slots = 0;
    int ordinal = -1;
    std::uint8_t uuid[16] = {};
    mxlGpuReader reader = nullptr;
    std::string error;
    // The copy's memory, imported into the context's device.
    mxlGpuCudaMemory memory = nullptr;
    std::uint64_t base = 0;
    std::uint64_t grainSize = 0;
    std::uint64_t generation = 0;
    std::uint64_t imports = 0;
    std::chrono::steady_clock::time_point nextImport{};
    bool hostWanted = false;
    bool loggedOtherGpu = false;

    Impl(std::string d, std::string f, CUcontext ctx, std::uint32_t s)
        : domainPath(std::move(d))
        , flowId(std::move(f))
        , context(ctx)
        , slots(s)
    {
        auto const& a = readerApi();
        auto* cu = driver();
        if (!a.ok || cu == nullptr)
        {
            error = a.ok ? "no_cuda" : a.missing;
            return;
        }
        Scope const scope(cu, context);
        CUdevice device = 0;
        if (!scope || cu->cuCtxGetDevice(&device) != CUDA_SUCCESS)
        {
            error = "cuda_context";
            return;
        }
        ordinal = static_cast<int>(device);
        if (a.cudaUuid(ordinal, uuid) != MXL_GPU_OK)
        {
            error = "cuda_uuid";
            return;
        }
        std::string const options = slots > 0 ? "{\"slots\": " + std::to_string(slots) + "}" : std::string();
        auto const status = a.createReader(domainPath.c_str(), flowId.c_str(), uuid, options.empty() ? nullptr : options.c_str(), &reader);
        if (status != MXL_GPU_OK)
        {
            reader = nullptr;
            error = std::string("reader_") + a.statusName(status);
            return;
        }
        log::info("gpu_flow_reader", {{"flow", flowId}, {"gpu", std::to_string(ordinal)}, {"slots", std::to_string(slots)}});
    }

    void dropImport()
    {
        if (memory != nullptr)
        {
            // Every kernel that read it has finished (read() synchronizes).
            Scope const scope(driver(), context);
            readerApi().cudaFree(memory);
            memory = nullptr;
            base = 0;
            grainSize = 0;
        }
    }

    ~Impl()
    {
        dropImport();
        if (reader != nullptr)
        {
            if (hostWanted)
            {
                readerApi().wantHost(reader, false);
            }
            readerApi().releaseReader(reader);
        }
    }

    // The copy's memory: at the start (retried every 500 ms) and after Stale.
    bool import(gpuinput::Miss* miss)
    {
        if (memory != nullptr)
        {
            return true;
        }
        auto const now = std::chrono::steady_clock::now();
        if (now < nextImport)
        {
            *miss = gpuinput::Miss::NoCopy;
            return false;
        }
        nextImport = now + std::chrono::milliseconds(500);
        auto const& a = readerApi();
        mxlGpuMemory m{};
        auto const status = a.getMemory(reader, &m);
        if (status != MXL_GPU_OK)
        {
            *miss = status == MXL_GPU_ERR_NOT_READY ? gpuinput::Miss::NotReady : gpuinput::Miss::NoCopy;
            return false;
        }
        if (std::memcmp(m.deviceUuid, uuid, sizeof(uuid)) != 0)
        {
            ::close(m.fd);
            if (!loggedOtherGpu)
            {
                log::warn("gpu_flow_other_gpu", {{"flow", flowId}, {"gpu", std::to_string(ordinal)}});
                loggedOtherGpu = true;
            }
            *miss = gpuinput::Miss::OtherGpu;
            return false;
        }
        std::uint64_t const size = m.grainSize;
        std::uint64_t const gen = m.generation;
        auto* cu = driver();
        Scope const scope(cu, context);
        if (!scope)
        {
            ::close(m.fd);
            *miss = gpuinput::Miss::Error;
            return false;
        }
        mxlGpuCudaMemory imported = nullptr;
        std::uint64_t pointer = 0;
        auto const done = a.cudaImport(ordinal, &m, &pointer, &imported); // consumes m.fd
        if (done != MXL_GPU_OK)
        {
            log::warn("gpu_flow_import_failed", {{"flow", flowId}, {"status", a.statusName(done)}});
            *miss = gpuinput::Miss::Error;
            return false;
        }
        memory = imported;
        base = pointer;
        grainSize = size;
        generation = gen;
        ++imports;
        log::info("gpu_flow_imported", {{"flow", flowId}, {"generation", std::to_string(gen)}, {"slots", std::to_string(m.slotCount)}});
        return true;
    }

    gpuinput::Miss missOf(mxlGpuStatus status)
    {
        switch (status)
        {
        case MXL_GPU_ERR_NOT_READY:
            return gpuinput::Miss::NotReady;
        case MXL_GPU_ERR_TIMEOUT:
            return gpuinput::Miss::Timeout;
        case MXL_GPU_ERR_TOO_LATE:
            return gpuinput::Miss::TooLate;
        case MXL_GPU_ERR_STALE:
            return gpuinput::Miss::Stale;
        case MXL_GPU_ERR_OTHER_GPU:
            return gpuinput::Miss::OtherGpu;
        default:
            return gpuinput::Miss::Error;
        }
    }

    bool read(std::uint64_t index, std::uint64_t timeoutNs, int width, int height, AVFrame* frame, gpuinput::Miss* miss)
    {
        if (reader == nullptr)
        {
            *miss = gpuinput::Miss::NoCopy;
            return false;
        }
        if (!import(miss))
        {
            return false;
        }
        std::size_t const rowBytes = v210Stride(width);
        if (grainSize < rowBytes * static_cast<std::size_t>(height))
        {
            *miss = gpuinput::Miss::Error;
            return false;
        }
        auto const& a = readerApi();
        std::uint64_t offset = 0;
        auto status = a.waitGrain(reader, generation, index, timeoutNs, &offset, nullptr);
        if (status == MXL_GPU_OK)
        {
            if (!cudaconvert::toNv12FromDevice(base + offset, rowBytes, width, height, false, frame))
            {
                *miss = gpuinput::Miss::Error;
                return false;
            }
            // The kernel has finished: the frame is valid only if the slot still holds grain `index`.
            status = a.checkGrain(reader, generation, index);
            if (status == MXL_GPU_OK)
            {
                return true;
            }
            *miss = status == MXL_GPU_ERR_STALE ? gpuinput::Miss::Stale : gpuinput::Miss::CheckFailed;
        }
        else
        {
            *miss = missOf(status);
        }
        if (*miss == gpuinput::Miss::Stale)
        {
            // A new filler: import its memory on the next grain.
            dropImport();
            nextImport = {};
        }
        return false;
    }
};

GpuFlowReader::GpuFlowReader(std::string domainPath, std::string flowId, void* context, std::uint32_t slots)
    : impl_(std::make_unique<Impl>(std::move(domainPath), std::move(flowId), static_cast<CUcontext>(context), slots))
{
}

GpuFlowReader::~GpuFlowReader() = default;

bool GpuFlowReader::ok() const
{
    return impl_->reader != nullptr;
}

std::string const& GpuFlowReader::error() const
{
    return impl_->error;
}

std::uint32_t GpuFlowReader::slots() const
{
    return impl_->slots;
}

bool GpuFlowReader::read(std::uint64_t index, std::uint64_t timeoutNs, int width, int height, AVFrame* frame, gpuinput::Miss* miss)
{
    return impl_->read(index, timeoutNs, width, height, frame, miss);
}

void GpuFlowReader::wantHost(bool want)
{
    if (impl_->reader != nullptr && want != impl_->hostWanted && readerApi().wantHost(impl_->reader, want) == MXL_GPU_OK)
    {
        impl_->hostWanted = want;
    }
}

int GpuFlowReader::gpu() const
{
    return impl_->ordinal;
}

std::uint64_t GpuFlowReader::imports() const
{
    return impl_->imports;
}

std::uint64_t GpuFlowReader::generation() const
{
    return impl_->generation;
}

struct GpuFlowWriter::Impl
{
    MxlVideoWriter& host;
    std::string channel;
    bool hostAlways = false;
    std::size_t grainSize = 0;

    CUcontext context = nullptr;
    CUstream stream = nullptr;
    int ordinal = -1;
    std::uint8_t uuid[16] = {};
    mxlGpuCudaMemory memory = nullptr;
    std::uint64_t base = 0;
    mxlGpuWriter writer = nullptr;
    mxlGpuHostDemand demand = nullptr;
    std::uint32_t slots = 0;
    bool failed = false;
    std::string reason;
    std::chrono::steady_clock::time_point retryAt{};
    std::chrono::steady_clock::time_point wantCheckAt{};
    bool lastWanted = false;
    bool loggedWanted = false;
    // Host grains registered with CUDA (page-locked), by address.
    std::map<std::uint8_t*, bool> registered;
    std::vector<std::uint8_t> staging;
    bool stagingRegistered = false;

    GpuFlowStatus stats;

    Impl(MxlVideoWriter& h, std::string c, bool always)
        : host(h)
        , channel(std::move(c))
        , hostAlways(always)
        , grainSize(h.grainSize())
    {
        stats.host = always ? "always" : "on-demand";
        stats.state = "waiting";
    }

    void releaseCopy()
    {
        if (writer != nullptr)
        {
            api().releaseWriter(writer);
            writer = nullptr;
        }
        if (memory != nullptr)
        {
            api().cudaFree(memory);
            memory = nullptr;
            base = 0;
        }
    }

    ~Impl()
    {
        releaseCopy();
        if (demand != nullptr)
        {
            api().releaseHostDemand(demand);
        }
        auto* cu = driver();
        Scope const scope(cu, context);
        if (scope)
        {
            auto const& h = hostRegister();
            for (auto const& [pointer, ok] : registered)
            {
                if (ok && h.unreg != nullptr)
                {
                    h.unreg(pointer);
                }
            }
            if (stagingRegistered && h.unreg != nullptr)
            {
                h.unreg(staging.data());
            }
            if (stream != nullptr)
            {
                cu->cuStreamDestroy(stream);
            }
        }
    }

    void fail(std::string const& why)
    {
        reason = why;
        failed = true;
        stats.state = "error";
        stats.reason = why;
        releaseCopy();
        log::error("gpu_flow_failed", {{"channel", channel}, {"flow", host.flowId()}, {"reason", why}});
    }

    // Allocates the ring (16 slots or what readers ask for) and becomes its filler.
    mxlGpuStatus allocate(std::uint32_t wanted)
    {
        releaseCopy();
        std::uint32_t const count = std::min(kMaxSlots, std::max(kSlots, wanted));
        mxlGpuWriterConfig config{};
        auto status = api().cudaAllocate(ordinal, grainSize, count, &config, &base, &memory);
        if (status != MXL_GPU_OK)
        {
            return status;
        }
        config.flags = MXL_GPU_WRITER_NATIVE;
        status = api().createWriter(host.domainPath().c_str(), host.flowId().c_str(), &config, kLockTimeoutNs, &writer);
        ::close(config.fd);
        if (status != MXL_GPU_OK)
        {
            writer = nullptr;
            api().cudaFree(memory);
            memory = nullptr;
            base = 0;
            return status;
        }
        slots = count;
        stats.slots = count;
        stats.generation = api().generation(writer);
        return MXL_GPU_OK;
    }

    bool open(CUcontext ctx)
    {
        if (writer != nullptr)
        {
            return true;
        }
        if (failed || ctx == nullptr || grainSize == 0)
        {
            return false;
        }
        auto const now = std::chrono::steady_clock::now();
        if (now < retryAt)
        {
            return false;
        }
        retryAt = now + std::chrono::seconds(1);
        auto* cu = driver();
        if (context == nullptr)
        {
            Scope const scope(cu, ctx);
            CUdevice device = 0;
            if (!scope || cu->cuCtxGetDevice(&device) != CUDA_SUCCESS || cu->cuStreamCreate(&stream, CU_STREAM_NON_BLOCKING) != CUDA_SUCCESS)
            {
                fail("cuda_context");
                return false;
            }
            context = ctx;
            ordinal = static_cast<int>(device);
            stats.gpu = ordinal;
            if (api().cudaUuid(ordinal, uuid) != MXL_GPU_OK)
            {
                fail("cuda_uuid");
                return false;
            }
        }
        else if (ctx != context)
        {
            // Another device than the copy's: not supported (the gateway decodes on one GPU).
            return false;
        }
        Scope const scope(cu, context);
        std::uint32_t wanted = 0;
        api().wantedSlots(host.domainPath().c_str(), host.flowId().c_str(), uuid, &wanted);
        auto const status = allocate(wanted);
        if (status == MXL_GPU_ERR_LOCKED || status == MXL_GPU_ERR_TIMEOUT)
        {
            // An agent fills the copy from the host grains and lets go within its poll interval.
            stats.reason = "filler_busy";
            return false;
        }
        if (status != MXL_GPU_OK)
        {
            fail(std::string("open_") + api().statusName(status));
            return false;
        }
        if (demand == nullptr && api().createHostDemand(host.instance(), host.domainPath().c_str(), host.flowId().c_str(), &demand) != MXL_GPU_OK)
        {
            demand = nullptr; // mxlGpuHostWanted(nullptr) is true: host grains are written
        }
        stats.state = "active";
        stats.reason.clear();
        wantCheckAt = now + std::chrono::milliseconds(500);
        log::info("gpu_flow_filling", {{"channel", channel},
                                          {"flow", host.flowId()},
                                          {"gpu", std::to_string(ordinal)},
                                          {"slots", std::to_string(slots)},
                                          {"generation", std::to_string(stats.generation)},
                                          {"host", stats.host}});
        return true;
    }

    // A reader asked for a deeper ring: a bigger one, a new generation (readers import it again).
    bool grow()
    {
        auto const now = std::chrono::steady_clock::now();
        if (now < wantCheckAt)
        {
            return true;
        }
        wantCheckAt = now + std::chrono::milliseconds(500);
        std::uint32_t wanted = 0;
        if (api().writerWantedSlots(writer, &wanted) != MXL_GPU_OK || wanted <= slots)
        {
            return true;
        }
        auto const was = slots;
        auto const status = allocate(wanted);
        if (status != MXL_GPU_OK)
        {
            fail(std::string("grow_") + api().statusName(status));
            return false;
        }
        ++stats.grows;
        log::info("gpu_flow_grown", {{"channel", channel},
                                        {"flow", host.flowId()},
                                        {"slots", std::to_string(slots)},
                                        {"was", std::to_string(was)},
                                        {"generation", std::to_string(stats.generation)}});
        return true;
    }

    bool wantHost()
    {
        bool const wanted = hostAlways || api().hostWanted(demand, kHostWindowNs);
        if (!loggedWanted || wanted != lastWanted)
        {
            log::info("gpu_flow_host", {{"channel", channel}, {"flow", host.flowId()}, {"written", wanted ? "true" : "false"}});
            loggedWanted = true;
            lastWanted = wanted;
        }
        stats.hostWanted = wanted;
        return wanted;
    }

    void pageLock(std::uint8_t* pointer, std::size_t size)
    {
        if (registered.count(pointer) == 0)
        {
            auto const& h = hostRegister();
            registered[pointer] = h.reg != nullptr && h.reg(pointer, (size + 4095) & ~std::size_t{4095}, 0) == CUDA_SUCCESS;
        }
    }

    // The slot is written: publish it, then the host grain (from `toHost`, or invalid).
    bool publish(std::uint64_t index, std::function<bool(std::uint8_t*, std::size_t)> const& toHost)
    {
        if (api().commitGrain(writer, index) != MXL_GPU_OK)
        {
            fail("commit");
            return false;
        }
        ++stats.grains;
        stats.generation = api().generation(writer);
        if (wantHost())
        {
            auto const started = std::chrono::steady_clock::now();
            if (host.writeOrInvalid(index, toHost))
            {
                ++stats.hostWritten;
                stats.hostMs = smooth(stats.hostMs, msSince(started));
            }
        }
        else if (host.writeOrInvalid(index, {}))
        {
            ++stats.hostSkipped;
        }
        return true;
    }

    bool writeDevice(std::uint64_t index, cudaconvert::DeviceV210 const& picture, int parity)
    {
        if (writer == nullptr || static_cast<CUcontext>(picture.context) != context)
        {
            return false;
        }
        auto* cu = driver();
        Scope const scope(cu, context);
        if (!scope || !grow())
        {
            return false;
        }
        auto const started = std::chrono::steady_clock::now();
        std::uint64_t offset = 0;
        if (api().beginGrain(writer, index, &offset) != MXL_GPU_OK)
        {
            fail("begin");
            return false;
        }
        CUdeviceptr const slot = base + offset;
        CUresult copied = CUDA_SUCCESS;
        if (parity < 0)
        {
            copied = cu->cuMemcpyDtoDAsync(slot, picture.pointer, std::min(picture.bytes, grainSize), stream);
        }
        else
        {
            // One field: the frame's rows of that parity, one after another.
            std::size_t const rows = std::min(grainSize / picture.rowBytes, static_cast<std::size_t>((picture.height + 1 - parity) / 2));
            CUDA_MEMCPY2D copy{};
            copy.srcMemoryType = CU_MEMORYTYPE_DEVICE;
            copy.srcDevice = picture.pointer + static_cast<std::size_t>(parity) * picture.rowBytes;
            copy.srcPitch = 2 * picture.rowBytes;
            copy.dstMemoryType = CU_MEMORYTYPE_DEVICE;
            copy.dstDevice = slot;
            copy.dstPitch = picture.rowBytes;
            copy.WidthInBytes = picture.rowBytes;
            copy.Height = rows;
            copied = cu->cuMemcpy2DAsync(&copy, stream);
        }
        if (copied != CUDA_SUCCESS || cu->cuStreamSynchronize(stream) != CUDA_SUCCESS)
        {
            fail("copy");
            return false;
        }
        stats.copyMs = smooth(stats.copyMs, msSince(started));
        return publish(index, [&](std::uint8_t* dst, std::size_t size) {
            pageLock(dst, size);
            return cu->cuMemcpyDtoHAsync(dst, slot, std::min(size, grainSize), stream) == CUDA_SUCCESS && cu->cuStreamSynchronize(stream) == CUDA_SUCCESS;
        });
    }

    bool writeFill(std::uint64_t index, std::function<void(std::uint8_t*, std::size_t)> const& fill)
    {
        if (writer == nullptr)
        {
            return false;
        }
        auto* cu = driver();
        Scope const scope(cu, context);
        if (!scope || !grow())
        {
            return false;
        }
        auto const started = std::chrono::steady_clock::now();
        if (staging.size() != grainSize)
        {
            auto const& h = hostRegister();
            if (stagingRegistered && h.unreg != nullptr)
            {
                h.unreg(staging.data());
            }
            staging.assign(grainSize, 0);
            stagingRegistered = h.reg != nullptr && h.reg(staging.data(), staging.size(), 0) == CUDA_SUCCESS;
        }
        fill(staging.data(), staging.size());
        std::uint64_t offset = 0;
        if (api().beginGrain(writer, index, &offset) != MXL_GPU_OK)
        {
            fail("begin");
            return false;
        }
        if (cu->cuMemcpyHtoDAsync(base + offset, staging.data(), staging.size(), stream) != CUDA_SUCCESS || cu->cuStreamSynchronize(stream) != CUDA_SUCCESS)
        {
            fail("upload");
            return false;
        }
        stats.copyMs = smooth(stats.copyMs, msSince(started));
        return publish(index, [&](std::uint8_t* dst, std::size_t size) {
            std::memcpy(dst, staging.data(), std::min(size, staging.size()));
            return true;
        });
    }
};

GpuFlowWriter::GpuFlowWriter(MxlVideoWriter& host, std::string channel, bool hostAlways)
    : impl_(std::make_unique<Impl>(host, std::move(channel), hostAlways))
{
}

GpuFlowWriter::~GpuFlowWriter() = default;

bool GpuFlowWriter::open(void* context)
{
    return impl_->open(static_cast<CUcontext>(context));
}

bool GpuFlowWriter::isOpen() const
{
    return impl_->writer != nullptr;
}

bool GpuFlowWriter::failed() const
{
    return impl_->failed;
}

bool GpuFlowWriter::writeDevice(std::uint64_t index, cudaconvert::DeviceV210 const& picture, int parity)
{
    return impl_->writeDevice(index, picture, parity);
}

bool GpuFlowWriter::writeFill(std::uint64_t index, std::function<void(std::uint8_t*, std::size_t)> const& fill)
{
    return impl_->writeFill(index, fill);
}

void GpuFlowWriter::status(GpuFlowStatus& out) const
{
    auto const convertMs = out.convertMs;
    out = impl_->stats;
    out.convertMs = convertMs;
}
} // namespace srtgw

#else

namespace srtgw
{
bool gpuflow::available(std::string* why)
{
    if (why != nullptr)
    {
        *why = "not_built";
    }
    return false;
}

bool gpuflow::readerAvailable(std::string* why)
{
    if (why != nullptr)
    {
        *why = "not_built";
    }
    return false;
}

struct GpuFlowReader::Impl
{
    std::uint32_t slots = 0;
    std::string error = "not_built";
};

GpuFlowReader::GpuFlowReader(std::string, std::string, void*, std::uint32_t slots)
    : impl_(std::make_unique<Impl>())
{
    impl_->slots = slots;
}

GpuFlowReader::~GpuFlowReader() = default;

bool GpuFlowReader::ok() const
{
    return false;
}

std::string const& GpuFlowReader::error() const
{
    return impl_->error;
}

std::uint32_t GpuFlowReader::slots() const
{
    return impl_->slots;
}

bool GpuFlowReader::read(std::uint64_t, std::uint64_t, int, int, AVFrame*, gpuinput::Miss* miss)
{
    *miss = gpuinput::Miss::NoCopy;
    return false;
}

void GpuFlowReader::wantHost(bool)
{
}

int GpuFlowReader::gpu() const
{
    return -1;
}

std::uint64_t GpuFlowReader::imports() const
{
    return 0;
}

std::uint64_t GpuFlowReader::generation() const
{
    return 0;
}

struct GpuFlowWriter::Impl
{
};

GpuFlowWriter::GpuFlowWriter(MxlVideoWriter&, std::string, bool)
{
}

GpuFlowWriter::~GpuFlowWriter() = default;

bool GpuFlowWriter::open(void*)
{
    return false;
}

bool GpuFlowWriter::isOpen() const
{
    return false;
}

bool GpuFlowWriter::failed() const
{
    return true;
}

bool GpuFlowWriter::writeDevice(std::uint64_t, cudaconvert::DeviceV210 const&, int)
{
    return false;
}

bool GpuFlowWriter::writeFill(std::uint64_t, std::function<void(std::uint8_t*, std::size_t)> const&)
{
    return false;
}

void GpuFlowWriter::status(GpuFlowStatus&) const
{
}
} // namespace srtgw
#endif
