#include "AmfEncoder.h"
#include <d3d10.h>
#include <d3d11.h>
#include <windows.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>

namespace tv {
namespace {

// Minimal AMD AMF C ABI definitions (zero external SDK dependency).
#define AMF_STD_CALL __stdcall

using amf_int32 = int32_t;
using amf_uint32 = uint32_t;
using amf_int64 = int64_t;
using amf_uint64 = uint64_t;
using amf_long = long;
using amf_size = size_t;
using amf_bool = bool;
using amf_pts = int64_t;
using amf_handle = void*;

enum AMF_RESULT : int {
    AMF_OK = 0,
    AMF_FAIL = 1,
    AMF_EOF = 23,
    AMF_REPEAT = 24,
    AMF_INPUT_FULL = 25,
};

enum AMF_MEMORY_TYPE : int {
    AMF_MEMORY_UNKNOWN = 0,
    AMF_MEMORY_HOST = 1,
    AMF_MEMORY_DX9 = 2,
    AMF_MEMORY_DX11 = 3,
};

enum AMF_DX_VERSION : int {
    AMF_DX9 = 900,
    AMF_DX9_EX = 910,
    AMF_DX11_0 = 1100,
    AMF_DX11_1 = 1110,
};

enum AMF_SURFACE_FORMAT : int {
    AMF_SURFACE_UNKNOWN = 0,
    AMF_SURFACE_NV12 = 1,
};

enum AMF_DATA_TYPE : int {
    AMF_DATA_BUFFER = 0,
    AMF_DATA_SURFACE = 1,
    AMF_DATA_AUDIO_BUFFER = 2,
    AMF_DATA_USER = 1000,
};

enum AMF_VARIANT_TYPE : int {
    AMF_VARIANT_EMPTY = 0,
    AMF_VARIANT_BOOL = 1,
    AMF_VARIANT_INT64 = 2,
    AMF_VARIANT_DOUBLE = 3,
    AMF_VARIANT_RECT = 4,
    AMF_VARIANT_SIZE = 5,
    AMF_VARIANT_POINT = 6,
    AMF_VARIANT_RATE = 7,
    AMF_VARIANT_RATIO = 8,
    AMF_VARIANT_COLOR = 9,
    AMF_VARIANT_STRING = 10,
    AMF_VARIANT_WSTRING = 11,
    AMF_VARIANT_INTERFACE = 12,
};

struct AMFRect { amf_int32 left, top, right, bottom; };
struct AMFSize { amf_int32 width, height; };
struct AMFPoint { amf_int32 x, y; };
struct AMFRate { amf_uint32 num, den; };
struct AMFRatio { amf_uint32 num, den; };
struct AMFColor { uint8_t r, g, b, a; };

struct AMFGuid {
    amf_uint32 data1;
    uint16_t data2;
    uint16_t data3;
    uint8_t data41, data42, data43, data44, data45, data46, data47, data48;
};

struct AMFInterface;
struct AMFPropertyStorage;
struct AMFData;
struct AMFBuffer;
struct AMFSurface;
struct AMFContext;
struct AMFComponent;
struct AMFFactory;

struct AMFVariantStruct {
    AMF_VARIANT_TYPE type;
    union {
        amf_bool boolValue;
        amf_int64 int64Value;
        double doubleValue;
        AMFRect rectValue;
        AMFSize sizeValue;
        AMFPoint pointValue;
        AMFRate rateValue;
        AMFRatio ratioValue;
        AMFColor colorValue;
        char* stringValue;
        wchar_t* wstringValue;
        AMFInterface* pInterface;
    };
};

static_assert(sizeof(AMFVariantStruct) == 24, "Unexpected AMFVariantStruct size");

constexpr AMFGuid kIidAmfBuffer = {
    0xb04b7248u, 0xb6f0u, 0x4321u, 0xb6u, 0x91u, 0xbau, 0xa4u, 0x74u, 0x0fu, 0x9fu, 0xcbu
};

// VCE H.264 encoder property keys & enums (VideoEncoderVCE.h)
constexpr const wchar_t* kAmfCompH264 = L"AMFVideoEncoderVCE_AVC";
constexpr const wchar_t* kPropUsage = L"Usage";
constexpr const wchar_t* kPropProfile = L"Profile";
constexpr const wchar_t* kPropQualityPreset = L"QualityPreset";
constexpr const wchar_t* kPropFrameSize = L"FrameSize";
constexpr const wchar_t* kPropFrameRate = L"FrameRate";
constexpr const wchar_t* kPropRateControl = L"RateControlMethod";
constexpr const wchar_t* kPropTargetBitrate = L"TargetBitrate";
constexpr const wchar_t* kPropPeakBitrate = L"PeakBitrate";
constexpr const wchar_t* kPropVbvBufferSize = L"VBVBufferSize";
constexpr const wchar_t* kPropBPicPattern = L"BPicturesPattern";
constexpr const wchar_t* kPropIdrPeriod = L"IDRPeriod";
constexpr const wchar_t* kPropHeaderSpacing = L"HeaderInsertionSpacing";
constexpr const wchar_t* kPropLowLatencyInternal = L"LowLatencyInternal";
constexpr const wchar_t* kPropMaxNumRefFrames = L"MaxNumRefFrames";
constexpr const wchar_t* kPropInColorProfile = L"InColorProfile";
constexpr const wchar_t* kPropOutColorProfile = L"OutColorProfile";
constexpr const wchar_t* kPropFullRangeColor = L"FullRangeColor";
constexpr const wchar_t* kPropForcePictureType = L"ForcePictureType";
constexpr const wchar_t* kPropInsertSps = L"InsertSPS";
constexpr const wchar_t* kPropInsertPps = L"InsertPPS";
constexpr const wchar_t* kPropOutputDataType = L"OutputDataType";

constexpr amf_int64 kUsageUltraLowLatency = 1;
constexpr amf_int64 kUsageLowLatency = 2;
constexpr amf_int64 kProfileBaseline = 66;
constexpr amf_int64 kProfileMain = 77;
constexpr amf_int64 kProfileHigh = 100;
constexpr amf_int64 kQualitySpeed = 1;
constexpr amf_int64 kRateControlCbr = 1;
constexpr amf_int64 kColorProfile709 = 1;
constexpr amf_int64 kPictureTypeIdr = 2;
constexpr amf_int64 kOutputDataTypeIdr = 0;

inline AMFVariantStruct makeBool(bool v) {
    AMFVariantStruct s{};
    s.type = AMF_VARIANT_BOOL;
    s.boolValue = v;
    return s;
}

inline AMFVariantStruct makeInt64(amf_int64 v) {
    AMFVariantStruct s{};
    s.type = AMF_VARIANT_INT64;
    s.int64Value = v;
    return s;
}

inline AMFVariantStruct makeSize(int w, int h) {
    AMFVariantStruct s{};
    s.type = AMF_VARIANT_SIZE;
    s.sizeValue = {w, h};
    return s;
}

inline AMFVariantStruct makeRate(amf_uint32 num, amf_uint32 den) {
    AMFVariantStruct s{};
    s.type = AMF_VARIANT_RATE;
    s.rateValue = {num, den};
    return s;
}

// C-style vtables matching AMF SDK binary layout slot-for-slot.
#define AMF_INTERFACE_VTBL_MEMBERS(T)                                                                 \
    amf_long (AMF_STD_CALL *Acquire)(T* pThis);                                                       \
    amf_long (AMF_STD_CALL *Release)(T* pThis);                                                       \
    AMF_RESULT (AMF_STD_CALL *QueryInterface)(T* pThis, const AMFGuid* interfaceID, void** ppInterface)

#define AMF_PROPERTY_STORAGE_VTBL_MEMBERS(T)                                                          \
    AMF_INTERFACE_VTBL_MEMBERS(T);                                                                    \
    AMF_RESULT (AMF_STD_CALL *SetProperty)(T* pThis, const wchar_t* name, AMFVariantStruct value);    \
    AMF_RESULT (AMF_STD_CALL *GetProperty)(T* pThis, const wchar_t* name, AMFVariantStruct* pValue);  \
    amf_bool (AMF_STD_CALL *HasProperty)(T* pThis, const wchar_t* name);                              \
    amf_size (AMF_STD_CALL *GetPropertyCount)(T* pThis);                                              \
    AMF_RESULT (AMF_STD_CALL *GetPropertyAt)(T* pThis, amf_size index, wchar_t* name,                 \
                                             amf_size nameSize, AMFVariantStruct* pValue);            \
    AMF_RESULT (AMF_STD_CALL *Clear)(T* pThis);                                                       \
    AMF_RESULT (AMF_STD_CALL *AddTo)(T* pThis, AMFPropertyStorage* pDest,                             \
                                     amf_bool overwrite, amf_bool deep);                              \
    AMF_RESULT (AMF_STD_CALL *CopyTo)(T* pThis, AMFPropertyStorage* pDest, amf_bool deep);            \
    void (AMF_STD_CALL *AddObserver)(T* pThis, void* pObserver);                                      \
    void (AMF_STD_CALL *RemoveObserver)(T* pThis, void* pObserver)

#define AMF_PROPERTY_STORAGE_EX_VTBL_MEMBERS(T)                                                       \
    AMF_PROPERTY_STORAGE_VTBL_MEMBERS(T);                                                             \
    amf_size (AMF_STD_CALL *GetPropertiesInfoCount)(T* pThis);                                        \
    AMF_RESULT (AMF_STD_CALL *GetPropertyInfoAt)(T* pThis, amf_size index, const void** ppInfo);      \
    AMF_RESULT (AMF_STD_CALL *GetPropertyInfo)(T* pThis, const wchar_t* name, const void** ppInfo);   \
    AMF_RESULT (AMF_STD_CALL *ValidateProperty)(T* pThis, const wchar_t* name,                        \
                                                AMFVariantStruct value, AMFVariantStruct* pOutValidated)

#define AMF_DATA_VTBL_MEMBERS(T)                                                                      \
    AMF_PROPERTY_STORAGE_VTBL_MEMBERS(T);                                                             \
    AMF_MEMORY_TYPE (AMF_STD_CALL *GetMemoryType)(T* pThis);                                          \
    AMF_RESULT (AMF_STD_CALL *Duplicate)(T* pThis, AMF_MEMORY_TYPE type, AMFData** ppData);           \
    AMF_RESULT (AMF_STD_CALL *Convert)(T* pThis, AMF_MEMORY_TYPE type);                               \
    AMF_RESULT (AMF_STD_CALL *Interop)(T* pThis, AMF_MEMORY_TYPE type);                               \
    AMF_DATA_TYPE (AMF_STD_CALL *GetDataType)(T* pThis);                                              \
    amf_bool (AMF_STD_CALL *IsReusable)(T* pThis);                                                    \
    void (AMF_STD_CALL *SetPts)(T* pThis, amf_pts pts);                                               \
    amf_pts (AMF_STD_CALL *GetPts)(T* pThis);                                                         \
    void (AMF_STD_CALL *SetDuration)(T* pThis, amf_pts duration);                                     \
    amf_pts (AMF_STD_CALL *GetDuration)(T* pThis)

struct AMFDataVtbl {
    AMF_DATA_VTBL_MEMBERS(AMFData);
};
struct AMFData {
    const AMFDataVtbl* pVtbl;
};

struct AMFBufferVtbl {
    AMF_DATA_VTBL_MEMBERS(AMFBuffer);
    AMF_RESULT (AMF_STD_CALL *SetSize)(AMFBuffer* pThis, amf_size newSize);
    amf_size (AMF_STD_CALL *GetSize)(AMFBuffer* pThis);
    void* (AMF_STD_CALL *GetNative)(AMFBuffer* pThis);
    void (AMF_STD_CALL *AddBufferObserver)(AMFBuffer* pThis, void* pObserver);
    void (AMF_STD_CALL *RemoveBufferObserver)(AMFBuffer* pThis, void* pObserver);
};
struct AMFBuffer {
    const AMFBufferVtbl* pVtbl;
};

struct AMFSurfaceVtbl {
    AMF_DATA_VTBL_MEMBERS(AMFSurface);
};
struct AMFSurface {
    const AMFSurfaceVtbl* pVtbl;
};

struct AMFContextVtbl {
    AMF_PROPERTY_STORAGE_VTBL_MEMBERS(AMFContext);
    AMF_RESULT (AMF_STD_CALL *Terminate)(AMFContext* pThis);
    // DX9
    AMF_RESULT (AMF_STD_CALL *InitDX9)(AMFContext* pThis, void* pDX9Device);
    void* (AMF_STD_CALL *GetDX9Device)(AMFContext* pThis, AMF_DX_VERSION dxVersionRequired);
    AMF_RESULT (AMF_STD_CALL *LockDX9)(AMFContext* pThis);
    AMF_RESULT (AMF_STD_CALL *UnlockDX9)(AMFContext* pThis);
    // DX11
    AMF_RESULT (AMF_STD_CALL *InitDX11)(AMFContext* pThis, void* pDX11Device, AMF_DX_VERSION dxVersionRequired);
    void* (AMF_STD_CALL *GetDX11Device)(AMFContext* pThis, AMF_DX_VERSION dxVersionRequired);
    AMF_RESULT (AMF_STD_CALL *LockDX11)(AMFContext* pThis);
    AMF_RESULT (AMF_STD_CALL *UnlockDX11)(AMFContext* pThis);
    // OpenCL
    AMF_RESULT (AMF_STD_CALL *InitOpenCL)(AMFContext* pThis, void* pCommandQueue);
    void* (AMF_STD_CALL *GetOpenCLContext)(AMFContext* pThis);
    void* (AMF_STD_CALL *GetOpenCLCommandQueue)(AMFContext* pThis);
    void* (AMF_STD_CALL *GetOpenCLDeviceID)(AMFContext* pThis);
    AMF_RESULT (AMF_STD_CALL *GetOpenCLComputeFactory)(AMFContext* pThis, void** ppFactory);
    AMF_RESULT (AMF_STD_CALL *InitOpenCLEx)(AMFContext* pThis, void* pDevice);
    AMF_RESULT (AMF_STD_CALL *LockOpenCL)(AMFContext* pThis);
    AMF_RESULT (AMF_STD_CALL *UnlockOpenCL)(AMFContext* pThis);
    // OpenGL
    AMF_RESULT (AMF_STD_CALL *InitOpenGL)(AMFContext* pThis, amf_handle hOpenGLContext,
                                          amf_handle hWindow, amf_handle hDC);
    amf_handle (AMF_STD_CALL *GetOpenGLContext)(AMFContext* pThis);
    amf_handle (AMF_STD_CALL *GetOpenGLDrawable)(AMFContext* pThis);
    AMF_RESULT (AMF_STD_CALL *LockOpenGL)(AMFContext* pThis);
    AMF_RESULT (AMF_STD_CALL *UnlockOpenGL)(AMFContext* pThis);
    // XV
    AMF_RESULT (AMF_STD_CALL *InitXV)(AMFContext* pThis, void* pXVDevice);
    void* (AMF_STD_CALL *GetXVDevice)(AMFContext* pThis);
    AMF_RESULT (AMF_STD_CALL *LockXV)(AMFContext* pThis);
    AMF_RESULT (AMF_STD_CALL *UnlockXV)(AMFContext* pThis);
    // Gralloc
    AMF_RESULT (AMF_STD_CALL *InitGralloc)(AMFContext* pThis, void* pGrallocDevice);
    void* (AMF_STD_CALL *GetGrallocDevice)(AMFContext* pThis);
    AMF_RESULT (AMF_STD_CALL *LockGralloc)(AMFContext* pThis);
    AMF_RESULT (AMF_STD_CALL *UnlockGralloc)(AMFContext* pThis);
    // Allocation
    AMF_RESULT (AMF_STD_CALL *AllocBuffer)(AMFContext* pThis, AMF_MEMORY_TYPE type,
                                           amf_size size, AMFBuffer** ppBuffer);
    AMF_RESULT (AMF_STD_CALL *AllocSurface)(AMFContext* pThis, AMF_MEMORY_TYPE type,
                                            AMF_SURFACE_FORMAT format, amf_int32 width,
                                            amf_int32 height, AMFSurface** ppSurface);
    AMF_RESULT (AMF_STD_CALL *AllocAudioBuffer)(AMFContext* pThis, AMF_MEMORY_TYPE type,
                                                int format, amf_int32 samples,
                                                amf_int32 sampleRate, amf_int32 channels,
                                                void** ppAudioBuffer);
    // Native wrappers
    AMF_RESULT (AMF_STD_CALL *CreateBufferFromHostNative)(AMFContext* pThis, void* pHostBuffer,
                                                          amf_size size, AMFBuffer** ppBuffer,
                                                          void* pObserver);
    AMF_RESULT (AMF_STD_CALL *CreateSurfaceFromHostNative)(AMFContext* pThis, AMF_SURFACE_FORMAT format,
                                                           amf_int32 width, amf_int32 height,
                                                           amf_int32 hPitch, amf_int32 vPitch,
                                                           void* pData, AMFSurface** ppSurface,
                                                           void* pObserver);
    AMF_RESULT (AMF_STD_CALL *CreateSurfaceFromDX9Native)(AMFContext* pThis, void* pDX9Surface,
                                                          AMFSurface** ppSurface, void* pObserver);
    AMF_RESULT (AMF_STD_CALL *CreateSurfaceFromDX11Native)(AMFContext* pThis, void* pDX11Surface,
                                                           AMFSurface** ppSurface, void* pObserver);
};
struct AMFContext {
    const AMFContextVtbl* pVtbl;
};

struct AMFComponentVtbl {
    AMF_PROPERTY_STORAGE_EX_VTBL_MEMBERS(AMFComponent);
    AMF_RESULT (AMF_STD_CALL *Init)(AMFComponent* pThis, AMF_SURFACE_FORMAT format,
                                    amf_int32 width, amf_int32 height);
    AMF_RESULT (AMF_STD_CALL *ReInit)(AMFComponent* pThis, amf_int32 width, amf_int32 height);
    AMF_RESULT (AMF_STD_CALL *Terminate)(AMFComponent* pThis);
    AMF_RESULT (AMF_STD_CALL *Drain)(AMFComponent* pThis);
    AMF_RESULT (AMF_STD_CALL *Flush)(AMFComponent* pThis);
    AMF_RESULT (AMF_STD_CALL *SubmitInput)(AMFComponent* pThis, AMFData* pData);
    AMF_RESULT (AMF_STD_CALL *QueryOutput)(AMFComponent* pThis, AMFData** ppData);
    AMFContext* (AMF_STD_CALL *GetContext)(AMFComponent* pThis);
    AMF_RESULT (AMF_STD_CALL *SetOutputDataAllocatorCB)(AMFComponent* pThis, void* callback);
    AMF_RESULT (AMF_STD_CALL *GetCaps)(AMFComponent* pThis, void** ppCaps);
    AMF_RESULT (AMF_STD_CALL *Optimize)(AMFComponent* pThis, void* pCallback);
};
struct AMFComponent {
    const AMFComponentVtbl* pVtbl;
};

struct AMFFactoryVtbl {
    AMF_RESULT (AMF_STD_CALL *CreateContext)(AMFFactory* pThis, AMFContext** ppContext);
    AMF_RESULT (AMF_STD_CALL *CreateComponent)(AMFFactory* pThis, AMFContext* pContext,
                                               const wchar_t* id, AMFComponent** ppComponent);
    AMF_RESULT (AMF_STD_CALL *SetCacheFolder)(AMFFactory* pThis, const wchar_t* path);
    const wchar_t* (AMF_STD_CALL *GetCacheFolder)(AMFFactory* pThis);
    AMF_RESULT (AMF_STD_CALL *GetDebug)(AMFFactory* pThis, void** ppDebug);
    AMF_RESULT (AMF_STD_CALL *GetTrace)(AMFFactory* pThis, void** ppTrace);
    AMF_RESULT (AMF_STD_CALL *GetPrograms)(AMFFactory* pThis, void** ppPrograms);
};
struct AMFFactory {
    const AMFFactoryVtbl* pVtbl;
};

template <typename T>
class AmfPtr {
public:
    AmfPtr() = default;
    ~AmfPtr() { reset(); }
    AmfPtr(const AmfPtr&) = delete;
    AmfPtr& operator=(const AmfPtr&) = delete;
    AmfPtr(AmfPtr&& other) noexcept : ptr_(other.ptr_) { other.ptr_ = nullptr; }
    AmfPtr& operator=(AmfPtr&& other) noexcept {
        if (this != &other) {
            reset();
            ptr_ = other.ptr_;
            other.ptr_ = nullptr;
        }
        return *this;
    }

    void reset(T* p = nullptr) {
        if (ptr_) ptr_->pVtbl->Release(ptr_);
        ptr_ = p;
    }
    T* get() const { return ptr_; }
    T** put() {
        reset();
        return &ptr_;
    }
    explicit operator bool() const { return ptr_ != nullptr; }

private:
    T* ptr_ = nullptr;
};

bool formatAmfErr(AMF_RESULT res, const char* op, std::string* err) {
    if (res == AMF_OK) return true;
    if (err) {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "%s (AMF_RESULT %d)", op, static_cast<int>(res));
        *err = buf;
    }
    return false;
}

AMFFactory* loadAmfFactory(std::string* err) {
    static std::mutex initMutex;
    static HMODULE module = nullptr;
    static AMFFactory* factory = nullptr;

    std::lock_guard lk(initMutex);
    if (factory) return factory;

    if (!module) {
#if defined(_M_X64) || defined(__x86_64__)
        module = LoadLibraryW(L"amfrt64.dll");
#else
        module = LoadLibraryW(L"amfrt32.dll");
#endif
        if (!module) {
            if (err) *err = "amfrt64.dll not available";
            return nullptr;
        }
    }

    using QueryVersionFn = AMF_RESULT (AMF_STD_CALL *)(amf_uint64*);
    using InitFn = AMF_RESULT (AMF_STD_CALL *)(amf_uint64, AMFFactory**);
    auto queryVersion = reinterpret_cast<QueryVersionFn>(GetProcAddress(module, "AMFQueryVersion"));
    auto initFn = reinterpret_cast<InitFn>(GetProcAddress(module, "AMFInit"));
    if (!queryVersion || !initFn) {
        if (err) *err = "Missing AMFQueryVersion/AMFInit exports in amfrt64.dll";
        return nullptr;
    }

    amf_uint64 version = 0;
    AMF_RESULT res = queryVersion(&version);
    if (!formatAmfErr(res, "AMFQueryVersion", err)) return nullptr;

    AMFFactory* fac = nullptr;
    res = initFn(version, &fac);
    if (!formatAmfErr(res, "AMFInit", err) || !fac) return nullptr;

    factory = fac;
    return factory;
}

struct AnnexBInspect {
    bool hasSps = false;
    bool hasPps = false;
    bool hasIdr = false;
    size_t spsOff = 0, spsLen = 0;
    size_t ppsOff = 0, ppsLen = 0;
};

AnnexBInspect inspectH264AnnexB(const uint8_t* data, size_t size) {
    AnnexBInspect out{};
    if (!data || size < 4) return out;

    auto findStartCode = [&](size_t from, size_t& scLen) -> size_t {
        for (size_t i = from; i + 3 <= size; ++i) {
            if (data[i] == 0 && data[i + 1] == 0) {
                if (data[i + 2] == 1) {
                    scLen = 3;
                    return i;
                }
                if (i + 4 <= size && data[i + 2] == 0 && data[i + 3] == 1) {
                    scLen = 4;
                    return i;
                }
            }
        }
        return size;
    };

    size_t scLen = 0;
    size_t pos = findStartCode(0, scLen);
    while (pos < size) {
        const size_t nalStart = pos + scLen;
        size_t nextScLen = 0;
        const size_t nextPos = findStartCode(nalStart, nextScLen);
        if (nalStart < nextPos) {
            const uint8_t nalType = data[nalStart] & 0x1Fu;
            if (nalType == 7) {
                out.hasSps = true;
                out.spsOff = pos;
                out.spsLen = nextPos - pos;
            } else if (nalType == 8) {
                out.hasPps = true;
                out.ppsOff = pos;
                out.ppsLen = nextPos - pos;
            } else if (nalType == 5) {
                out.hasIdr = true;
            }
        }
        pos = nextPos;
        scLen = nextScLen;
    }
    return out;
}

} // namespace

struct AmfEncoder::Impl {
    struct PtsEntry {
        int64_t pts = 0;
        std::chrono::steady_clock::time_point submitTime{};
        bool valid = false;
    };

    std::mutex mutex;
    std::mutex callbackMutex;
    Encoder::Packet packetCallback;

    AmfPtr<AMFContext> amfContext;
    AmfPtr<AMFComponent> encoder;

    ComPtr<ID3D11Device> encodeDevice;
    ComPtr<ID3D11DeviceContext> d3dContext;
    ComPtr<ID3D11DeviceContext> captureContext;
    ComPtr<ID3D11Texture2D> staging;
    ComPtr<ID3D11Texture2D> uploadStaging;
    ComPtr<ID3D11Texture2D> uploadTex;
    ComPtr<ID3D11Texture2D> copyFallbackTex;

    int width = 0;
    int height = 0;
    int fps = 60;
    int targetBitrate = 0;
    int appliedBitrate = 0;
    int pendingOutputs = 0;
    bool directWrapFailed = false;

    PtsEntry ptsRing[64]{};
    size_t ptsWrite = 0;

    std::vector<uint8_t> cachedSps;
    std::vector<uint8_t> cachedPps;
    std::vector<uint8_t> idrScratch;

    ~Impl() {
        {
            std::lock_guard clk(callbackMutex);
            packetCallback = {};
        }
        closeLocked();
    }

    void closeLocked() {
        if (encoder) {
            encoder.get()->pVtbl->Flush(encoder.get());
            encoder.get()->pVtbl->Terminate(encoder.get());
            encoder.reset();
        }
        if (amfContext) {
            amfContext.get()->pVtbl->Terminate(amfContext.get());
            amfContext.reset();
        }
        copyFallbackTex.Reset();
        uploadTex.Reset();
        uploadStaging.Reset();
        staging.Reset();
        if (d3dContext) d3dContext->Flush();
        d3dContext.Reset();
        captureContext.Reset();
        encodeDevice.Reset();
        pendingOutputs = 0;
    }

    bool configureAndInit(AMFFactory* factory, H264Profile h264Profile, amf_int64 usage, std::string* err) {
        AmfPtr<AMFComponent> comp;
        AMF_RESULT res = factory->pVtbl->CreateComponent(factory, amfContext.get(), kAmfCompH264, comp.put());
        if (!formatAmfErr(res, "AMF CreateComponent(H264)", err) || !comp) return false;

        auto setProp = [&](const wchar_t* key, AMFVariantStruct val) -> AMF_RESULT {
            return comp.get()->pVtbl->SetProperty(comp.get(), key, val);
        };

        res = setProp(kPropUsage, makeInt64(usage));
        if (!formatAmfErr(res, "AMF SetProperty(Usage)", err)) return false;

        amf_int64 profileVal = kProfileBaseline;
        if (h264Profile == H264Profile::High) profileVal = kProfileHigh;
        else if (h264Profile == H264Profile::Main) profileVal = kProfileMain;
        if (setProp(kPropProfile, makeInt64(profileVal)) != AMF_OK && profileVal != kProfileBaseline) {
            setProp(kPropProfile, makeInt64(kProfileBaseline));
        }

        setProp(kPropQualityPreset, makeInt64(kQualitySpeed));
        if (!formatAmfErr(setProp(kPropFrameSize, makeSize(width, height)), "AMF SetProperty(FrameSize)", err))
            return false;
        if (!formatAmfErr(setProp(kPropFrameRate, makeRate(static_cast<amf_uint32>(fps), 1u)),
                          "AMF SetProperty(FrameRate)", err))
            return false;

        setProp(kPropRateControl, makeInt64(kRateControlCbr));
        setProp(kPropTargetBitrate, makeInt64(targetBitrate));
        setProp(kPropPeakBitrate, makeInt64(targetBitrate));
        setProp(kPropVbvBufferSize, makeInt64(std::max(targetBitrate / 2, 100000)));
        setProp(kPropBPicPattern, makeInt64(0));
        setProp(kPropIdrPeriod, makeInt64(static_cast<amf_int64>(fps) * 4));
        setProp(kPropHeaderSpacing, makeInt64(0));
        setProp(kPropLowLatencyInternal, makeBool(true));
        setProp(kPropMaxNumRefFrames, makeInt64(1));
        setProp(kPropInColorProfile, makeInt64(kColorProfile709));
        setProp(kPropOutColorProfile, makeInt64(kColorProfile709));
        setProp(kPropFullRangeColor, makeBool(false));

        res = comp.get()->pVtbl->Init(comp.get(), AMF_SURFACE_NV12, width, height);
        if (!formatAmfErr(res, "AMF Component Init", err)) {
            comp.get()->pVtbl->Terminate(comp.get());
            return false;
        }

        encoder = std::move(comp);
        return true;
    }

    void applyBitrateLocked(int bitrate) {
        if (!encoder || bitrate <= 0) return;
        appliedBitrate = bitrate;
        encoder.get()->pVtbl->SetProperty(encoder.get(), kPropTargetBitrate, makeInt64(bitrate));
        encoder.get()->pVtbl->SetProperty(encoder.get(), kPropPeakBitrate, makeInt64(bitrate));
    }

    bool ensureNv12Texture(ComPtr<ID3D11Texture2D>& tex, std::string* err) {
        if (tex) return true;
        D3D11_TEXTURE2D_DESC td{};
        td.Width = static_cast<UINT>(width);
        td.Height = static_cast<UINT>(height);
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_NV12;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        return setHrError(encodeDevice->CreateTexture2D(&td, nullptr, &tex), "Create AMF NV12 texture", err);
    }

    bool uploadNv12Locked(const uint8_t* srcData, UINT srcRowPitch, std::string* err) {
        if (!ensureNv12Texture(uploadTex, err)) return false;
        if (!uploadStaging) {
            D3D11_TEXTURE2D_DESC td{};
            td.Width = static_cast<UINT>(width);
            td.Height = static_cast<UINT>(height);
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = DXGI_FORMAT_NV12;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_STAGING;
            td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            if (!setHrError(encodeDevice->CreateTexture2D(&td, nullptr, &uploadStaging),
                            "Create AMF upload staging texture", err))
                return false;
        }
        D3D11_MAPPED_SUBRESOURCE dst{};
        if (!setHrError(d3dContext->Map(uploadStaging.Get(), 0, D3D11_MAP_WRITE, 0, &dst),
                        "Map AMF upload staging texture", err))
            return false;
        const int rows = height * 3 / 2;
        const auto* srcRow = srcData;
        auto* dstRow = static_cast<uint8_t*>(dst.pData);
        for (int y = 0; y < rows; ++y) {
            std::memcpy(dstRow, srcRow, static_cast<size_t>(width));
            srcRow += srcRowPitch;
            dstRow += dst.RowPitch;
        }
        d3dContext->Unmap(uploadStaging.Get(), 0);
        d3dContext->CopyResource(uploadTex.Get(), uploadStaging.Get());
        return true;
    }

    bool emitOutputDataLocked(AMFData* data, std::string* err) {
        AmfPtr<AMFBuffer> buf;
        AMF_RESULT res = data->pVtbl->QueryInterface(data, &kIidAmfBuffer,
                                                     reinterpret_cast<void**>(buf.put()));
        if (!formatAmfErr(res, "AMF QueryInterface(AMFBuffer)", err) || !buf) return false;

        if (buf.get()->pVtbl->GetMemoryType(buf.get()) != AMF_MEMORY_HOST) {
            res = buf.get()->pVtbl->Convert(buf.get(), AMF_MEMORY_HOST);
            if (!formatAmfErr(res, "AMFBuffer Convert(HOST)", err)) return false;
        }

        const auto* ptr = static_cast<const uint8_t*>(buf.get()->pVtbl->GetNative(buf.get()));
        const size_t size = buf.get()->pVtbl->GetSize(buf.get());
        if (!ptr || size == 0) return true;

        const int64_t outPts = buf.get()->pVtbl->GetPts(buf.get());
        double encodeSeconds = 0.0;
        const auto now = std::chrono::steady_clock::now();
        for (auto& e : ptsRing) {
            if (e.valid && e.pts == outPts) {
                encodeSeconds = std::chrono::duration<double>(now - e.submitTime).count();
                e.valid = false;
                break;
            }
        }

        AMFVariantStruct typeVar{};
        bool isKey = false;
        if (buf.get()->pVtbl->GetProperty(buf.get(), kPropOutputDataType, &typeVar) == AMF_OK &&
            typeVar.type == AMF_VARIANT_INT64) {
            isKey = (typeVar.int64Value == kOutputDataTypeIdr);
        }

        const AnnexBInspect nal = inspectH264AnnexB(ptr, size);
        if (nal.hasSps) cachedSps.assign(ptr + nal.spsOff, ptr + nal.spsOff + nal.spsLen);
        if (nal.hasPps) cachedPps.assign(ptr + nal.ppsOff, ptr + nal.ppsOff + nal.ppsLen);
        if (nal.hasIdr) isKey = true;

        const uint8_t* emitPtr = ptr;
        size_t emitSize = size;
        if (isKey && (!nal.hasSps || !nal.hasPps) && !cachedSps.empty() && !cachedPps.empty()) {
            idrScratch.clear();
            idrScratch.reserve(cachedSps.size() + cachedPps.size() + size);
            if (!nal.hasSps) idrScratch.insert(idrScratch.end(), cachedSps.begin(), cachedSps.end());
            if (!nal.hasPps) idrScratch.insert(idrScratch.end(), cachedPps.begin(), cachedPps.end());
            idrScratch.insert(idrScratch.end(), ptr, ptr + size);
            emitPtr = idrScratch.data();
            emitSize = idrScratch.size();
        }

        if (pendingOutputs > 0) --pendingOutputs;

        Encoder::Packet cb;
        {
            std::lock_guard clk(callbackMutex);
            cb = packetCallback;
        }
        if (cb) {
            cb(EncodedPacket{emitPtr, emitSize, outPts, isKey, encodeSeconds});
        }
        return true;
    }

    // Polls QueryOutput; returns false only on hard AMF error.
    bool pollOutputsLocked(unsigned waitBudgetMs, bool untilEof, std::string* err) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(waitBudgetMs);
        for (;;) {
            AmfPtr<AMFData> outData;
            AMF_RESULT res = encoder.get()->pVtbl->QueryOutput(encoder.get(), outData.put());
            if (res == AMF_OK && outData) {
                if (!emitOutputDataLocked(outData.get(), err)) return false;
                if (!untilEof && pendingOutputs == 0) return true;
                continue;
            }
            if (res == AMF_EOF) {
                pendingOutputs = 0;
                return true;
            }
            if (res == AMF_REPEAT) {
                if (!untilEof && pendingOutputs == 0) return true;
                if (waitBudgetMs == 0 || std::chrono::steady_clock::now() >= deadline) return true;
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }
            return formatAmfErr(res, "AMF QueryOutput", err);
        }
    }

    bool submitTextureLocked(ID3D11Texture2D* tex, int64_t pts, bool key,
                             std::string* err, bool isStaticSettle) {
        if (!encoder || !amfContext) {
            if (err) *err = "AMF encoder not open";
            return false;
        }

        if (targetBitrate > 0 && targetBitrate != appliedBitrate) {
            applyBitrateLocked(targetBitrate);
        }
        (void)isStaticSettle;

        AmfPtr<AMFSurface> surface;
        AMF_RESULT res = AMF_FAIL;
        if (!directWrapFailed) {
            res = amfContext.get()->pVtbl->CreateSurfaceFromDX11Native(
                amfContext.get(), tex, surface.put(), nullptr);
        }
        if (res != AMF_OK || !surface) {
            // Fallback to a GPU-to-GPU copy on the same D3D11 device (still zero CPU copy).
            directWrapFailed = true;
            if (!ensureNv12Texture(copyFallbackTex, err)) return false;
            d3dContext->CopySubresourceRegion(copyFallbackTex.Get(), 0, 0, 0, 0, tex, 0, nullptr);
            res = amfContext.get()->pVtbl->CreateSurfaceFromDX11Native(
                amfContext.get(), copyFallbackTex.Get(), surface.put(), nullptr);
            if (!formatAmfErr(res, "AMF CreateSurfaceFromDX11Native", err) || !surface) return false;
        }

        auto* data = reinterpret_cast<AMFData*>(surface.get());
        data->pVtbl->SetPts(data, pts);
        data->pVtbl->SetDuration(data, 10000000LL / std::max(1, fps));
        if (key) {
            data->pVtbl->SetProperty(data, kPropForcePictureType, makeInt64(kPictureTypeIdr));
            data->pVtbl->SetProperty(data, kPropInsertSps, makeBool(true));
            data->pVtbl->SetProperty(data, kPropInsertPps, makeBool(true));
        }

        ptsRing[ptsWrite++ & 63u] = {pts, std::chrono::steady_clock::now(), true};

        constexpr int kMaxFullRetries = 20;
        for (int attempt = 0; attempt < kMaxFullRetries; ++attempt) {
            res = encoder.get()->pVtbl->SubmitInput(encoder.get(), data);
            if (res == AMF_OK) break;
            if (res == AMF_INPUT_FULL) {
                if (!pollOutputsLocked(2, false, err)) return false;
                continue;
            }
            return formatAmfErr(res, "AMF SubmitInput", err);
        }
        if (res != AMF_OK) return formatAmfErr(res, "AMF SubmitInput (input full)", err);

        ++pendingOutputs;
        // Ultra-low-latency / 0 B-frames typically produces the encoded packet immediately.
        return pollOutputsLocked(15, false, err);
    }
};

AmfEncoder::AmfEncoder() : impl_(std::make_unique<Impl>()) {}
AmfEncoder::~AmfEncoder() = default;

bool AmfEncoder::open(ID3D11Device* device, int width, int height, int fps, int bitrate,
                      ID3D11Device* encodeDevice, std::string* err, H264Profile h264Profile) {
    std::lock_guard lk(impl_->mutex);
    if (impl_->encoder) {
        if (err) *err = "AMF encoder already open";
        return false;
    }
    if (!encodeDevice) encodeDevice = device;
    if (!encodeDevice) {
        if (err) *err = "No D3D11 device for AMF encoder";
        return false;
    }

    AMFFactory* factory = loadAmfFactory(err);
    if (!factory) return false;

    impl_->encodeDevice = encodeDevice;
    impl_->encodeDevice->GetImmediateContext(&impl_->d3dContext);
    impl_->width = width;
    impl_->height = height;
    impl_->fps = std::max(1, fps);
    impl_->targetBitrate = std::max(1, bitrate);
    impl_->appliedBitrate = impl_->targetBitrate;
    impl_->pendingOutputs = 0;
    impl_->directWrapFailed = false;
    impl_->cachedSps.clear();
    impl_->cachedPps.clear();
    for (auto& e : impl_->ptsRing) e.valid = false;
    impl_->ptsWrite = 0;

    if (device && device != encodeDevice) {
        device->GetImmediateContext(&impl_->captureContext);
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = static_cast<UINT>(width);
        desc.Height = static_cast<UINT>(height);
        desc.Format = DXGI_FORMAT_NV12;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (!setHrError(device->CreateTexture2D(&desc, nullptr, &impl_->staging),
                        "Create AMF cross-GPU staging surface", err)) {
            impl_->closeLocked();
            return false;
        }
    }

    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(impl_->encodeDevice->QueryInterface(IID_PPV_ARGS(&mt)))) {
        mt->SetMultithreadProtected(TRUE);
    }

    AMF_RESULT res = factory->pVtbl->CreateContext(factory, impl_->amfContext.put());
    if (!formatAmfErr(res, "AMF CreateContext", err) || !impl_->amfContext) {
        impl_->closeLocked();
        return false;
    }

    res = impl_->amfContext.get()->pVtbl->InitDX11(impl_->amfContext.get(),
                                                   impl_->encodeDevice.Get(), AMF_DX11_0);
    if (res != AMF_OK) {
        res = impl_->amfContext.get()->pVtbl->InitDX11(impl_->amfContext.get(),
                                                       impl_->encodeDevice.Get(), AMF_DX11_1);
    }
    if (!formatAmfErr(res, "AMFContext InitDX11", err)) {
        impl_->closeLocked();
        return false;
    }

    std::string ullErr;
    if (!impl_->configureAndInit(factory, h264Profile, kUsageUltraLowLatency, &ullErr)) {
        if (!impl_->configureAndInit(factory, h264Profile, kUsageLowLatency, err)) {
            impl_->closeLocked();
            return false;
        }
    }
    return true;
}

void AmfEncoder::setPacketCallback(Encoder::Packet callback) {
    std::lock_guard clk(impl_->callbackMutex);
    impl_->packetCallback = std::move(callback);
}

bool AmfEncoder::encode(ID3D11Texture2D* texture, int64_t pts, bool key,
                        std::string* err, bool isStaticSettle) {
    if (!texture) {
        if (err) *err = "Missing input texture";
        return false;
    }
    std::lock_guard lk(impl_->mutex);
    if (impl_->staging) {
        impl_->captureContext->CopyResource(impl_->staging.Get(), texture);
        D3D11_MAPPED_SUBRESOURCE src{};
        if (!setHrError(impl_->captureContext->Map(impl_->staging.Get(), 0, D3D11_MAP_READ, 0, &src),
                        "Read cross-GPU frame for AMF", err))
            return false;
        const bool uploaded = impl_->uploadNv12Locked(
            static_cast<const uint8_t*>(src.pData), src.RowPitch, err);
        impl_->captureContext->Unmap(impl_->staging.Get(), 0);
        if (!uploaded) return false;
        return impl_->submitTextureLocked(impl_->uploadTex.Get(), pts, key, err, isStaticSettle);
    }
    return impl_->submitTextureLocked(texture, pts, key, err, isStaticSettle);
}

bool AmfEncoder::encodeNv12(const uint8_t* nv12, int64_t pts, bool key,
                            std::string* err, bool isStaticSettle) {
    if (!nv12) {
        if (err) *err = "Missing NV12 frame";
        return false;
    }
    std::lock_guard lk(impl_->mutex);
    if (!impl_->uploadNv12Locked(nv12, static_cast<UINT>(impl_->width), err)) return false;
    return impl_->submitTextureLocked(impl_->uploadTex.Get(), pts, key, err, isStaticSettle);
}

bool AmfEncoder::waitPending(unsigned timeoutMs, std::string* err) {
    std::lock_guard lk(impl_->mutex);
    if (!impl_->encoder) return true;
    if (!impl_->pollOutputsLocked(timeoutMs, false, err)) return false;
    if (impl_->pendingOutputs > 0) {
        if (err) *err = "Timed out waiting for pending AMF encoder output";
        return false;
    }
    return true;
}

bool AmfEncoder::drain(unsigned timeoutMs, std::string* err) {
    std::lock_guard lk(impl_->mutex);
    if (!impl_->encoder) return true;
    AMF_RESULT res = impl_->encoder.get()->pVtbl->Drain(impl_->encoder.get());
    if (res != AMF_OK && res != AMF_EOF) {
        return formatAmfErr(res, "AMF Drain", err);
    }
    return impl_->pollOutputsLocked(timeoutMs, true, err);
}

void AmfEncoder::setBitrate(int bitrate) {
    if (bitrate <= 0) return;
    std::lock_guard lk(impl_->mutex);
    impl_->targetBitrate = bitrate;
    impl_->applyBitrateLocked(bitrate);
}

} // namespace tv
