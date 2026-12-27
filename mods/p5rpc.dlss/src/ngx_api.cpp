#include <windows.h>

#include <cstdio>
#include <string>
#include <vector>

#include "core/hook.h"
#include "core/log.h"
#include "ngx_api.h"

namespace {

// Own NGX project GUID and engine version. TODO: confirm whether NVIDIA must register it.
constexpr const char *project_id = "a3f0c6d2-5e1b-4c7a-9d84-2b6e1f0c9a57";
constexpr const char *engine_version = "1.0";
constexpr const wchar_t *core_file_name =
    L"\\_nvngx.dll";        // appended to the NGX core folder

// NVAPI interface IDs for the D3D11 CUDA interop path that NGX's cubin kernels use
// (`nvapi_interface.h`). Proton's `nvapi64.dll` (dxvk-nvapi) implements the cubin launch and
// texture-object calls, but leaves these two view-object calls unimplemented.
constexpr uint32_t cuda_independent_view_id = 0x34D2AFA8;
constexpr uint32_t cuda_merged_texture_sampler_id = 0x5D637D8F;
constexpr uint32_t create_uav_id = 0x74A497A1;
constexpr uint32_t create_srv_id = 0x65CB431E;
constexpr uint32_t create_sampler_id = 0x89ECA416;
constexpr uint32_t get_cuda_texture_object_id = 0x9006FA68;

// `NvAPI_Status` values (`nvapi_lite_common.h`).
constexpr int nvapi_ok = 0;
constexpr int nvapi_error = -1;
constexpr int nvapi_no_implementation = -3;
constexpr int nvapi_invalid_argument = -5;

using QueryInterfaceFunction = void *(*)(uint32_t);
using CreateUavFunction = int (*)(ID3D11Device *, ID3D11Resource *,
                                  const D3D11_UNORDERED_ACCESS_VIEW_DESC *,
                                  ID3D11UnorderedAccessView **, uint32_t *);
using CreateSrvFunction = int (*)(ID3D11Device *, ID3D11Resource *,
                                  const D3D11_SHADER_RESOURCE_VIEW_DESC *,
                                  ID3D11ShaderResourceView **, uint32_t *);
using CreateSamplerFunction = int (*)(ID3D11Device *, const D3D11_SAMPLER_DESC *,
                                      ID3D11SamplerState **, uint32_t *);
using GetCudaTextureObjectFunction = int (*)(ID3D11Device *, uint32_t, uint32_t, uint32_t *);

// `NVAPI_D3D11_GET_CUDA_INDEPENDENT_VIEW_OBJECT_TYPE` (`nvapi.h`).
enum CudaViewType : uint32_t {
    cuda_view_surface = 0,
    cuda_view_texture = 1,
    cuda_view_sampler = 2,
};

// The first pointer of `NVAPI_D3D11_GET_CUDA_VIEW_OBJECT` is the view's `D3D11_*_DESC`.
struct CudaViewObject {
    const void *desc;
    void *view;
};

// `NVAPI_D3D11_GET_CUDA_INDEPENDENT_VIEW_OBJECT_PARAMS` and
// `NVAPI_D3D11_GET_CUDA_MERGED_TEXTURE_SAMPLER_OBJECT_PARAMS` on x64 (`nvapi.h`).
struct CudaIndependentViewParams {
    size_t struct_size_in;
    size_t struct_size_out;
    ID3D11Device *device;
    ID3D11Resource *resource;
    uint32_t type;
    CudaViewObject desc;
    uint64_t handle;
};

struct CudaMergedTextureSamplerParams {
    size_t struct_size_in;
    size_t struct_size_out;
    ID3D11Device *device;
    ID3D11Resource *resource;
    CudaViewObject tex_desc;
    CudaViewObject sampler_desc;
    uint64_t handle;
};

static_assert(sizeof(CudaIndependentViewParams) == 0x40);
static_assert(sizeof(CudaMergedTextureSamplerParams) == 0x48);

// A registry value under `HKEY_LOCAL_MACHINE`.
struct RegistryValue {
    const wchar_t *key;
    const wchar_t *name;
};

// Registry values that can hold the NGX core folder, in the order of `NGXLoadCoreLibrary`.
constexpr RegistryValue core_folder_values[] = {
    {
        .key = L"System\\CurrentControlSet\\Services\\nvlddmkm\\Parameters\\NGXCore",
        .name = L"NGXPath",
    },
    {
        .key = L"System\\CurrentControlSet\\Services\\nvlddmkm\\NGXCore",
        .name = L"NGXPath",
    },
    {
        .key = L"SOFTWARE\\NVIDIA Corporation\\Global\\NGXCore",
        .name = L"FullPath",
    },
};

// `NVSDK_NGX_Parameter` vtable slots in MSVC order (reverse-engineering.md, "NGX core library").
enum ParameterSlot {
    SET_D3D11_RESOURCE = 2,
    SET_INT = 3,
    SET_UINT = 4,
    SET_DOUBLE = 5,
    SET_FLOAT = 6,
    SET_ULL = 7,
    GET_INT = 11,
    GET_UINT = 12,
    GET_DOUBLE = 13,
    GET_FLOAT = 14,
    GET_ULL = 15,
};

// Types of the `_nvngx.dll` exports, which differ from the SDK's static-library API
// (reverse-engineering.md, "NGX core library").
using InitFunction = NVSDK_NGX_Result (*)(const char *project_id,
                                          NVSDK_NGX_EngineType engine_type,
                                          const char *engine_version,
                                          const wchar_t *data_folder,
                                          ID3D11Device *device,
                                          NVSDK_NGX_Version version,
                                          const NVSDK_NGX_FeatureCommonInfo *Info);
using GetParametersFunction = NVSDK_NGX_Result (*)(NVSDK_NGX_Parameter **parameters);
using CreateFeatureFunction = NVSDK_NGX_Result (*)(ID3D11DeviceContext *context,
                                                   NVSDK_NGX_Feature feature,
                                                   NVSDK_NGX_Parameter *parameters,
                                                   NVSDK_NGX_Handle **handle);
using EvaluateFeatureFunction = NVSDK_NGX_Result (*)(ID3D11DeviceContext *context,
                                                     const NVSDK_NGX_Handle *Handle,
                                                     const NVSDK_NGX_Parameter *parameters,
                                                     void *progress_callback);
using ReleaseFeatureFunction = NVSDK_NGX_Result (*)(NVSDK_NGX_Handle *Handle);

// The core library exports that the mod calls, filled by `loadCore`.
struct CoreFunctions {
    InitFunction init;
    GetParametersFunction getCapabilityParameters;
    CreateFeatureFunction createFeature;
    EvaluateFeatureFunction evaluateFeature;
    ReleaseFeatureFunction releaseFeature;
};

constinit CoreFunctions Exports = {};
constinit NVSDK_NGX_Parameter *CapabilityParameters = nullptr;        // set by `ngx::start`


// `findParameterMethod` reads the method at `slot` from the vtable of `parameters`. The vtable
// pointer is the first field of the object, as in any MSVC class with virtual functions.
template <typename Function>
Function findParameterMethod(const NVSDK_NGX_Parameter *parameters, ParameterSlot slot) {
    void *const *vtable = *reinterpret_cast<void *const *const *>(parameters);
    return reinterpret_cast<Function>(vtable[slot]);
}


// `setParameter` calls the setter at `slot` for the parameter `name`. An x64 MSVC method takes
// `this` as a hidden first argument, so that a plain function pointer can call it.
template <typename Value>
void setParameter(NVSDK_NGX_Parameter *parameters,
                  ParameterSlot slot,
                  const char *name,
                  Value value) {

    using Setter = void (*)(NVSDK_NGX_Parameter *, const char *, Value);
    findParameterMethod<Setter>(parameters, slot)(parameters, name, value);
}


// `getParameter` calls the getter at `slot` for the parameter `name`, the same way as
// `setParameter`, and returns the NGX result.
template <typename Value>
NVSDK_NGX_Result getParameter(NVSDK_NGX_Parameter *parameters,
                              ParameterSlot slot,
                              const char *name,
                              Value *value) {

    using Getter = NVSDK_NGX_Result (*)(NVSDK_NGX_Parameter *, const char *, Value *);
    return findParameterMethod<Getter>(parameters, slot)(parameters, name, value);
}


// `writeNgxLog` is the NGX logging callback. It writes each NGX message to the mod log, without
// the line ending that NGX adds and the mod log adds again.
void NVSDK_CONV writeNgxLog(const char *message, NVSDK_NGX_Logging_Level, NVSDK_NGX_Feature) {
    std::string line = message;
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) {
        line.pop_back();
    }
    core::writeLog("NGX: %s", line.c_str());
}


// `resolve` stores the address of the export `name` in `function`, and describes a missing
// export in `error`.
template <typename Function>
bool resolve(HMODULE Library, const char *name, Function *function, std::string *error) {
    // A direct cast from `FARPROC` could trigger the GCC warning `-Wcast-function-type`; the cast
    // through `void*` avoids it.
    FARPROC address = GetProcAddress(Library, name);
    *function = reinterpret_cast<Function>(reinterpret_cast<void *>(address));
    if (*function == nullptr) {
        *error = std::string("the NGX core library has no ") + name;
        return false;
    }
    return true;
}


// `loadCore` loads the NVIDIA driver's NGX core library, `_nvngx.dll`, and fills `Functions`
// with its exports. The SDK's static library would do this, but it builds only with MSVC.
bool loadCore(CoreFunctions &Functions, std::string *error) {
    // The NGX core folder comes from the first registry value in `core_folder_values` that
    // exists.
    std::wstring folder;
    bool is_found = false;
    for (const RegistryValue &Value : core_folder_values) {
        wchar_t path[MAX_PATH] = {};
        DWORD path_byte_count = sizeof path;
        LSTATUS status = RegGetValueW(HKEY_LOCAL_MACHINE, Value.key, Value.name, RRF_RT_REG_SZ,
                                      nullptr, path, &path_byte_count);
        if (status == ERROR_SUCCESS) {
            folder = path;
            is_found = true;
            break;
        }
    }
    if (!is_found) {
        *error = "the NVIDIA driver has no NGX core folder in the registry";
        return false;
    }

    std::wstring path = folder + core_file_name;
    HMODULE Library = LoadLibraryW(path.c_str());
    if (Library == nullptr) {
        *error = "cannot load _nvngx.dll (error " + std::to_string(GetLastError()) + ")";
        return false;
    }

    bool is_resolved =
        resolve(Library, "NVSDK_NGX_D3D11_Init_ProjectID", &Functions.init, error) &&
        resolve(Library, "NVSDK_NGX_D3D11_GetCapabilityParameters",
                &Functions.getCapabilityParameters, error) &&
        resolve(Library, "NVSDK_NGX_D3D11_CreateFeature", &Functions.createFeature, error) &&
        resolve(Library, "NVSDK_NGX_D3D11_EvaluateFeature", &Functions.evaluateFeature, error) &&
        resolve(Library, "NVSDK_NGX_D3D11_ReleaseFeature", &Functions.releaseFeature, error);
    return is_resolved;
}


// `formatResult` formats an NGX result code as 8 hexadecimal digits for the log.
std::string formatResult(NVSDK_NGX_Result result) {
    char text[16];
    std::snprintf(text, sizeof text, "0x%08X", static_cast<unsigned>(result));
    return text;
}


// DXVK-NVAPI functions used to turn a D3D11 view into a CUDA object handle.
struct CudaInteropFunctions {
    CreateUavFunction create_uav = nullptr;
    CreateSrvFunction create_srv = nullptr;
    CreateSamplerFunction create_sampler = nullptr;
    GetCudaTextureObjectFunction get_cuda_texture_object = nullptr;
};

constinit CudaInteropFunctions Interop = {};
constinit QueryInterfaceFunction OriginalQueryInterface = nullptr;
constinit bool IsCudaViewShimActive = false;

// `resolveInterop` reads the DXVK-NVAPI functions through the unhooked query interface.
bool resolveInterop(QueryInterfaceFunction query, CudaInteropFunctions *functions) {
    auto resolve = [query](uint32_t id) -> void * { return query(id); };
    functions->create_uav = reinterpret_cast<CreateUavFunction>(resolve(create_uav_id));
    functions->create_srv = reinterpret_cast<CreateSrvFunction>(resolve(create_srv_id));
    functions->create_sampler = reinterpret_cast<CreateSamplerFunction>(resolve(create_sampler_id));
    functions->get_cuda_texture_object =
        reinterpret_cast<GetCudaTextureObjectFunction>(resolve(get_cuda_texture_object_id));
    return functions->create_uav != nullptr && functions->create_srv != nullptr &&
           functions->create_sampler != nullptr && functions->get_cuda_texture_object != nullptr;
}

// DXVK's CUDA view handles have no implicit lifetime management, so every view behind a handle
// given to NGX is kept alive for the rest of the session.
std::vector<IUnknown *> &KeptViews = *new std::vector<IUnknown *>();

void keepView(IUnknown *view) {
    if (view != nullptr) {
        view->AddRef();
        KeptViews.push_back(view);
    }
}

// `typedFormat` converts a typeless texture format to a typed one for a view created from the
// resource alone; NGX's cubin kernels use float or UNORM textures.
DXGI_FORMAT typedFormat(DXGI_FORMAT format) {
    switch (format) {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R32G32B32_TYPELESS: return DXGI_FORMAT_R32G32B32_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS: return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R32_TYPELESS: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R16_TYPELESS: return DXGI_FORMAT_R16_FLOAT;
    case DXGI_FORMAT_R8_TYPELESS: return DXGI_FORMAT_R8_UNORM;
    default: return format;
    }
}

// `texture2DDesc` reads the description of a 2D, single-sample, single-array texture resource.
bool texture2DDesc(ID3D11Resource *resource, D3D11_TEXTURE2D_DESC *desc) {
    ID3D11Texture2D *texture = nullptr;
    if (FAILED(resource->QueryInterface(IID_PPV_ARGS(&texture)))) {
        return false;
    }
    texture->GetDesc(desc);
    texture->Release();
    return desc->ArraySize == 1 && desc->SampleDesc.Count == 1;
}

bool defaultUavDesc(ID3D11Resource *resource, D3D11_UNORDERED_ACCESS_VIEW_DESC *desc) {
    D3D11_TEXTURE2D_DESC texture = {};
    if (!texture2DDesc(resource, &texture)) {
        return false;
    }
    *desc = {
        .Format = typedFormat(texture.Format),
        .ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
        .Texture2D = {.MipSlice = 0},
    };
    return true;
}

bool defaultSrvDesc(ID3D11Resource *resource, D3D11_SHADER_RESOURCE_VIEW_DESC *desc) {
    D3D11_TEXTURE2D_DESC texture = {};
    if (!texture2DDesc(resource, &texture)) {
        return false;
    }
    *desc = {
        .Format = typedFormat(texture.Format),
        .ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
        .Texture2D = {.MostDetailedMip = 0, .MipLevels = 1},
    };
    return true;
}

D3D11_SAMPLER_DESC defaultSamplerDesc() {
    return {
        .Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR,
        .AddressU = D3D11_TEXTURE_ADDRESS_CLAMP,
        .AddressV = D3D11_TEXTURE_ADDRESS_CLAMP,
        .AddressW = D3D11_TEXTURE_ADDRESS_CLAMP,
        .MipLODBias = 0,
        .MaxAnisotropy = 1,
        .ComparisonFunc = D3D11_COMPARISON_NEVER,
        .BorderColor = {},
        .MinLOD = 0,
        .MaxLOD = D3D11_FLOAT32_MAX,
    };
}

// `createCudaSurface` creates a DXVK UAV and returns its `vkGetImageViewHandleNVX` handle, which
// is a CUDA surface object the cubin kernels can write to. NGX uses the returned UAV to look up
// the underlying D3D11 resource for `NvAPI_D3D11_LaunchCubinShader`.
uint32_t createCudaSurface(ID3D11Device *device,
                           ID3D11Resource *resource,
                           const D3D11_UNORDERED_ACCESS_VIEW_DESC *desc,
                           ID3D11UnorderedAccessView **out_view) {
    D3D11_UNORDERED_ACCESS_VIEW_DESC fallback = {};
    if (desc == nullptr) {
        if (!defaultUavDesc(resource, &fallback)) {
            return 0;
        }
        desc = &fallback;
    }
    ID3D11UnorderedAccessView *view = nullptr;
    uint32_t handle = 0;
    int status = Interop.create_uav(device, resource, desc, &view, &handle);
    if (status != nvapi_ok || view == nullptr || handle == 0) {
        core::writeLog("NVAPI shim: CreateUnorderedAccessView failed (%d, handle 0x%X).", status,
                       handle);
        return 0;
    }
    keepView(view);
    *out_view = view;
    return handle;
}

constinit ID3D11Device *CachedSamplerDevice = nullptr;
constinit uint32_t CachedDefaultSamplerHandle = 0;

// `createCudaTextureObject` creates an SRV and a sampler, and returns their combined
// `vkGetImageViewHandleNVX` handle, which is a CUDA texture object for the cubin kernels.
uint32_t createCudaTextureObject(ID3D11Device *device,
                                 ID3D11Resource *resource,
                                 const D3D11_SHADER_RESOURCE_VIEW_DESC *srv_desc,
                                 const D3D11_SAMPLER_DESC *sampler_desc,
                                 ID3D11ShaderResourceView **out_srv) {
    D3D11_SHADER_RESOURCE_VIEW_DESC fallback_srv = {};
    if (srv_desc == nullptr) {
        if (!defaultSrvDesc(resource, &fallback_srv)) {
            return 0;
        }
        srv_desc = &fallback_srv;
    }
    D3D11_SAMPLER_DESC fallback_sampler = defaultSamplerDesc();
    bool uses_default_sampler = sampler_desc == nullptr;
    if (uses_default_sampler) {
        sampler_desc = &fallback_sampler;
    }

    ID3D11ShaderResourceView *srv = nullptr;
    uint32_t srv_handle = 0;
    int status = Interop.create_srv(device, resource, srv_desc, &srv, &srv_handle);
    if (status != nvapi_ok || srv == nullptr) {
        core::writeLog("NVAPI shim: CreateShaderResourceView failed (%d).", status);
        return 0;
    }
    keepView(srv);

    uint32_t sampler_handle = 0;
    if (uses_default_sampler && device == CachedSamplerDevice && CachedDefaultSamplerHandle != 0) {
        sampler_handle = CachedDefaultSamplerHandle;
    } else {
        ID3D11SamplerState *sampler = nullptr;
        status = Interop.create_sampler(device, sampler_desc, &sampler, &sampler_handle);
        if (status != nvapi_ok || sampler == nullptr) {
            core::writeLog("NVAPI shim: CreateSamplerState failed (%d).", status);
            return 0;
        }
        keepView(sampler);
        if (uses_default_sampler) {
            CachedSamplerDevice = device;
            CachedDefaultSamplerHandle = sampler_handle;
        }
    }

    uint32_t texture_handle = 0;
    status = Interop.get_cuda_texture_object(device, srv_handle, sampler_handle, &texture_handle);
    if (status != nvapi_ok || texture_handle == 0) {
        core::writeLog("NVAPI shim: GetCudaTextureObject failed (%d, handle 0x%X).", status,
                       texture_handle);
        return 0;
    }
    if (out_srv != nullptr) {
        *out_srv = srv;
    }
    return texture_handle;
}

int getCudaIndependentViewObject(CudaIndependentViewParams *params) {
    if (params == nullptr || params->struct_size_in < sizeof(*params)) {
        return nvapi_invalid_argument;
    }
    params->struct_size_out = sizeof(*params);
    if (params->device == nullptr || params->resource == nullptr) {
        return nvapi_invalid_argument;
    }
    static bool has_logged = false;
    if (!has_logged) {
        has_logged = true;
        core::writeLog("NVAPI shim: GetCudaIndependentViewObject type=%u resource=0x%llX.",
                       params->type, core::hex(params->resource));
    }

    uint32_t handle = 0;
    if (params->type == cuda_view_surface) {
        D3D11_UNORDERED_ACCESS_VIEW_DESC existing_desc = {};
        const D3D11_UNORDERED_ACCESS_VIEW_DESC *desc =
            static_cast<const D3D11_UNORDERED_ACCESS_VIEW_DESC *>(params->desc.desc);
        if (params->desc.view != nullptr) {
            static_cast<ID3D11UnorderedAccessView *>(params->desc.view)->GetDesc(&existing_desc);
            desc = &existing_desc;
        }
        ID3D11UnorderedAccessView *view = nullptr;
        handle = createCudaSurface(params->device, params->resource, desc, &view);
        if (handle == 0) {
            return nvapi_error;
        }
        params->desc.view = view;
    } else if (params->type == cuda_view_texture) {
        D3D11_SHADER_RESOURCE_VIEW_DESC existing_desc = {};
        const D3D11_SHADER_RESOURCE_VIEW_DESC *desc =
            static_cast<const D3D11_SHADER_RESOURCE_VIEW_DESC *>(params->desc.desc);
        if (params->desc.view != nullptr) {
            static_cast<ID3D11ShaderResourceView *>(params->desc.view)->GetDesc(&existing_desc);
            desc = &existing_desc;
        }
        ID3D11ShaderResourceView *view = nullptr;
        handle = createCudaTextureObject(params->device, params->resource, desc, nullptr, &view);
        if (handle == 0) {
            return nvapi_error;
        }
        params->desc.view = view;
    } else {
        return nvapi_no_implementation;
    }
    params->handle = handle;
    return nvapi_ok;
}

int getCudaMergedTextureSamplerObject(CudaMergedTextureSamplerParams *params) {
    if (params == nullptr || params->struct_size_in < sizeof(*params)) {
        return nvapi_invalid_argument;
    }
    params->struct_size_out = sizeof(*params);
    if (params->device == nullptr || params->resource == nullptr) {
        return nvapi_invalid_argument;
    }
    static bool has_logged = false;
    if (!has_logged) {
        has_logged = true;
        core::writeLog("NVAPI shim: GetCudaMergedTextureSamplerObject resource=0x%llX.",
                       core::hex(params->resource));
    }

    uint32_t handle = createCudaTextureObject(
        params->device, params->resource,
        static_cast<const D3D11_SHADER_RESOURCE_VIEW_DESC *>(params->tex_desc.desc),
        static_cast<const D3D11_SAMPLER_DESC *>(params->sampler_desc.desc), nullptr);
    if (handle == 0) {
        return nvapi_error;
    }
    params->handle = handle;
    return nvapi_ok;
}

// `queryInterfaceDetour` supplies the two missing D3D11 CUDA view interfaces on Wine/Proton and
// forwards every other NVAPI interface to the original `nvapi_QueryInterface`.
void *queryInterfaceDetour(uint32_t id) {
    if (IsCudaViewShimActive) {
        if (id == cuda_independent_view_id) {
            return reinterpret_cast<void *>(&getCudaIndependentViewObject);
        }
        if (id == cuda_merged_texture_sampler_id) {
            return reinterpret_cast<void *>(&getCudaMergedTextureSamplerObject);
        }
    }
    return OriginalQueryInterface(id);
}

using IndependentViewFunction = int (*)(CudaIndependentViewParams *);
using MergedViewFunction = int (*)(CudaMergedTextureSamplerParams *);

constinit IndependentViewFunction OriginalIndependentView = nullptr;
constinit MergedViewFunction OriginalMergedView = nullptr;

// `independentViewDetour` falls back to the shim when a non-null DXVK-NVAPI stub reports no
// implementation; NGX may have cached the stub pointer before the query-interface hook.
int independentViewDetour(CudaIndependentViewParams *params) {
    if (OriginalIndependentView != nullptr) {
        int status = OriginalIndependentView(params);
        if (status != nvapi_no_implementation) {
            return status;
        }
    }
    return getCudaIndependentViewObject(params);
}

int mergedViewDetour(CudaMergedTextureSamplerParams *params) {
    if (OriginalMergedView != nullptr) {
        int status = OriginalMergedView(params);
        if (status != nvapi_no_implementation) {
            return status;
        }
    }
    return getCudaMergedTextureSamplerObject(params);
}

bool isWine() {
    HMODULE ntdll = GetModuleHandleA("ntdll.dll");
    return ntdll != nullptr && GetProcAddress(ntdll, "wine_get_version") != nullptr;
}

// `installCudaD3d11Interop` adds the missing NVAPI CUDA view interfaces when needed. Native
// Windows NVAPI already provides them, so the hook is installed only on Wine/Proton. The NVAPI
// library is intentionally left loaded, as NGX uses it too.
bool installCudaD3d11Interop(std::string *error) {
    HMODULE library = GetModuleHandleA("nvapi64.dll");
    if (library == nullptr) {
        library = LoadLibraryA("nvapi64.dll");
    }
    if (library == nullptr) {
        *error = "NVAPI is not available (cannot load nvapi64.dll)";
        return false;
    }
    auto query = reinterpret_cast<QueryInterfaceFunction>(
        reinterpret_cast<void *>(GetProcAddress(library, "nvapi_QueryInterface")));
    if (query == nullptr) {
        *error = "NVAPI is not available (nvapi_QueryInterface is missing)";
        return false;
    }
    void *independent = query(cuda_independent_view_id);
    void *merged = query(cuda_merged_texture_sampler_id);
    if (independent != nullptr && merged != nullptr && !isWine()) {
        return true;
    }
    if (!resolveInterop(query, &Interop)) {
        *error = "NVAPI has no D3D11 CUDA view support "
                 "(required DXVK-NVAPI interfaces are missing)";
        return false;
    }
    OriginalQueryInterface = query;
    uint8_t *target = reinterpret_cast<uint8_t *>(query);
    if (!core::createHook(target, &queryInterfaceDetour, &OriginalQueryInterface) ||
        !core::enableHook(target)) {
        *error = "NVAPI's query interface could not be hooked for D3D11 CUDA view support";
        return false;
    }
    IsCudaViewShimActive = true;

    // Some DXVK-NVAPI builds expose stub functions that return -3. NGX may already have cached
    // those pointers, so hook the stubs directly as well.
    if (independent != nullptr) {
        OriginalIndependentView = reinterpret_cast<IndependentViewFunction>(independent);
        uint8_t *function_target = reinterpret_cast<uint8_t *>(independent);
        if (core::createHook(function_target, &independentViewDetour, &OriginalIndependentView)) {
            core::enableHook(function_target);
        }
    }
    if (merged != nullptr) {
        OriginalMergedView = reinterpret_cast<MergedViewFunction>(merged);
        uint8_t *function_target = reinterpret_cast<uint8_t *>(merged);
        if (core::createHook(function_target, &mergedViewDetour, &OriginalMergedView)) {
            core::enableHook(function_target);
        }
    }

    core::writeLog("Installed the Linux NVAPI D3D11 CUDA view shim.");
    return true;
}


// `isDlssAvailable` checks the capability `parameters` for DLSS support. When DLSS is not
// available, it describes the cause and the NGX init result in `reason`.
bool isDlssAvailable(NVSDK_NGX_Parameter *parameters, std::string *reason) {
    int is_available = 0;
    NVSDK_NGX_Parameter_GetI(parameters, NVSDK_NGX_Parameter_SuperSampling_Available,
                             &is_available);
    if (is_available != 0) {
        return true;
    }

    int needs_driver = 0;
    int init_result = 0;
    NVSDK_NGX_Parameter_GetI(parameters, NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver,
                             &needs_driver);
    NVSDK_NGX_Parameter_GetI(parameters, NVSDK_NGX_Parameter_SuperSampling_FeatureInitResult,
                             &init_result);
    *reason = needs_driver != 0 ? "DLSS needs a newer NVIDIA driver"
                                : "DLSS is not available on this GPU";
    *reason += " (init result " + formatResult(static_cast<NVSDK_NGX_Result>(init_result)) + ")";
    return false;
}

}        // --------------------- END namespace ---------------------


// The SDK helpers in `nvsdk_ngx_helpers_d3d.h` call these C functions. The SDK's static library
// would define them. Here they call the parameter vtable slots and the core library exports.
extern "C" {

// The `NVSDK_NGX_Parameter_Set*` and `NVSDK_NGX_Parameter_Get*` functions each set or get one
// parameter type through its vtable slot.
void NVSDK_NGX_Parameter_SetI(NVSDK_NGX_Parameter *parameters, const char *name, int value) {
    setParameter(parameters, SET_INT, name, value);
}


void NVSDK_NGX_Parameter_SetUI(NVSDK_NGX_Parameter *parameters,
                               const char *name,
                               unsigned int value) {

    setParameter(parameters, SET_UINT, name, value);
}


void NVSDK_NGX_Parameter_SetF(NVSDK_NGX_Parameter *parameters, const char *name, float value) {
    setParameter(parameters, SET_FLOAT, name, value);
}


void NVSDK_NGX_Parameter_SetD(NVSDK_NGX_Parameter *parameters, const char *name, double value) {
    setParameter(parameters, SET_DOUBLE, name, value);
}


void NVSDK_NGX_Parameter_SetULL(NVSDK_NGX_Parameter *parameters,
                                const char *name,
                                unsigned long long value) {

    setParameter(parameters, SET_ULL, name, value);
}


void NVSDK_NGX_Parameter_SetD3d11Resource(NVSDK_NGX_Parameter *parameters,
                                          const char *name,
                                          ID3D11Resource *value) {

    setParameter(parameters, SET_D3D11_RESOURCE, name, value);
}


NVSDK_NGX_Result NVSDK_NGX_Parameter_GetI(NVSDK_NGX_Parameter *parameters,
                                          const char *name,
                                          int *value) {

    return getParameter(parameters, GET_INT, name, value);
}


NVSDK_NGX_Result NVSDK_NGX_Parameter_GetUI(NVSDK_NGX_Parameter *parameters,
                                           const char *name,
                                           unsigned int *value) {

    return getParameter(parameters, GET_UINT, name, value);
}


NVSDK_NGX_Result NVSDK_NGX_Parameter_GetF(NVSDK_NGX_Parameter *parameters,
                                          const char *name,
                                          float *value) {

    return getParameter(parameters, GET_FLOAT, name, value);
}


NVSDK_NGX_Result NVSDK_NGX_Parameter_GetD(NVSDK_NGX_Parameter *parameters,
                                          const char *name,
                                          double *value) {

    return getParameter(parameters, GET_DOUBLE, name, value);
}


NVSDK_NGX_Result NVSDK_NGX_Parameter_GetULL(NVSDK_NGX_Parameter *parameters,
                                            const char *name,
                                            unsigned long long *value) {

    return getParameter(parameters, GET_ULL, name, value);
}


// `NVSDK_NGX_D3D11_CreateFeature` creates an NGX feature, such as DLSS, through the core library.
NVSDK_NGX_Result NVSDK_NGX_D3D11_CreateFeature(ID3D11DeviceContext *context,
                                               NVSDK_NGX_Feature feature,
                                               NVSDK_NGX_Parameter *parameters,
                                               NVSDK_NGX_Handle **handle) {

    return Exports.createFeature(context, feature, parameters, handle);
}


// `NVSDK_NGX_D3D11_EvaluateFeature_C` runs a created feature on the inputs in `parameters`.
NVSDK_NGX_Result NVSDK_NGX_D3D11_EvaluateFeature_C(ID3D11DeviceContext *context,
                                                   const NVSDK_NGX_Handle *Handle,
                                                   const NVSDK_NGX_Parameter *parameters,
                                                   PFN_NVSDK_NGX_ProgressCallback_C) {

    // The core export gets no progress callback, and the caller's callback is dropped.
    // TODO: confirm that DLSS never reports progress.
    return Exports.evaluateFeature(context, Handle, parameters, nullptr);
}
}


namespace ngx {

// `start` loads the NGX core library, starts NGX on `device` with `feature_folder` as its DLSS
// and data folder, and checks DLSS support. An NVIDIA app override loads the driver's own DLSS.
bool start(ID3D11Device *device, const std::wstring &feature_folder, std::string *error) {
    // NGX cannot create a D3D11 DLSS feature without NVAPI's CUDA view interfaces. On Wine/Proton
    // they are missing, so supply them from DXVK's NVX extensions before initializing NGX.
    if (!installCudaD3d11Interop(error)) {
        return false;
    }
    if (!loadCore(Exports, error)) {
        return false;
    }

    // NGX messages go only to the mod log, through `writeNgxLog`.
    const wchar_t *folders[] = {feature_folder.c_str()};
    NVSDK_NGX_FeatureCommonInfo Info = {
        .PathListInfo =
            {
                .Path = folders,
                .Length = 1,
            },
        .InternalData = nullptr,
        .LoggingInfo =
            {
                .LoggingCallback = writeNgxLog,
                .MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_OFF,
                .DisableOtherLoggingSinks = true,
            },
    };

    NVSDK_NGX_Result result =
        Exports.init(project_id, NVSDK_NGX_ENGINE_TYPE_CUSTOM, engine_version,
                     feature_folder.c_str(), device, NVSDK_NGX_Version_API, &Info);
    if (NVSDK_NGX_FAILED(result)) {
        *error = "NGX did not start (" + formatResult(result) + ")";
        return false;
    }

    result = Exports.getCapabilityParameters(&CapabilityParameters);
    if (NVSDK_NGX_FAILED(result) || CapabilityParameters == nullptr) {
        *error = "NGX has no capability parameters (" + formatResult(result) + ")";
        return false;
    }

    bool is_available = isDlssAvailable(CapabilityParameters, error);
    return is_available;
}


// `getCapabilityParameters` returns the capability parameters, or null until `start` has read
// them.
NVSDK_NGX_Parameter *getCapabilityParameters() {
    return CapabilityParameters;
}


// `releaseFeature` releases a feature that `NVSDK_NGX_D3D11_CreateFeature` created.
void releaseFeature(NVSDK_NGX_Handle *Handle) {
    Exports.releaseFeature(Handle);
}

}        // --------------------- END namespace ngx ---------------------
