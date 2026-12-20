// Shared by the local AI workers. Input storage must outlive Run.
// Each worker owns its own runtime and never holds a document handle.
#pragma once
#include "onnxruntime/onnxruntime_c_api.h"
#if defined(_WIN32)
#include "../../port/winshim.h"
#endif
#include <algorithm>
#include <cmath>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace oma::inference {
class OnnxModel {
  protected:
    template <class T> using Handle = std::unique_ptr<T, void (*)(T *)>;
    using Value = Handle<OrtValue>;
    const OrtApi &api;
    Handle<OrtEnv> env;
    Handle<OrtSessionOptions> options;
    Handle<OrtMemoryInfo> memory;
    const std::string directory;
    const std::string gpu;

    void check(OrtStatus *error) const {
        if (!error) return;
        const std::string reason = api.GetErrorMessage(error);
        api.ReleaseStatus(error);
        throw std::runtime_error("Local inference failed. " + reason.substr(0, 180));
    }
    Handle<OrtSession> load(const std::string &name, const OrtSessionOptions *config = nullptr) {
        OrtSession *session = nullptr;
#if defined(_WIN32)
        // The Windows ORT API takes wide paths.
        const std::string path = directory + name;
        const int wide = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
        std::wstring wpath(wide > 0 ? wide - 1 : 0, L'\0');
        if (wide > 1) MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), wide);
        check(api.CreateSession(env.get(), wpath.c_str(), config ? config : options.get(), &session));
#else
        check(api.CreateSession(env.get(), (directory + name).c_str(), config ? config : options.get(), &session));
#endif
        return {session, api.ReleaseSession};
    }
    Value tensor(float *data, std::initializer_list<int64_t> shape) {
        size_t count = 1;
        for (auto size : shape) count *= size;
        OrtValue *value = nullptr;
        check(api.CreateTensorWithDataAsOrtValue(memory.get(), data, count * sizeof(float), shape.begin(), shape.size(),
                                                ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &value));
        return {value, api.ReleaseValue};
    }
    template <size_t N, size_t M>
    std::vector<Value> run(OrtSession *session, const char *const (&names)[N], const OrtValue *const (&inputs)[N],
                           const char *const (&outputs)[M]) {
        OrtValue *raw[M] = {};
        std::vector<Value> values;
        values.reserve(M);
        auto status = api.Run(session, nullptr, names, inputs, N, outputs, M, raw);
        for (auto *value : raw) values.emplace_back(value, api.ReleaseValue);
        check(status);
        return values;
    }
    float *floats(const Value &value, std::initializer_list<int64_t> shape) {
        OrtTensorTypeAndShapeInfo *info = nullptr;
        check(api.GetTensorTypeAndShape(value.get(), &info));
        Handle<OrtTensorTypeAndShapeInfo> guard(info, api.ReleaseTensorTypeAndShapeInfo);
        ONNXTensorElementDataType type;
        size_t rank = 0;
        check(api.GetTensorElementType(info, &type));
        check(api.GetDimensionsCount(info, &rank));
        if (type != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT || rank != shape.size())
            throw std::runtime_error("Unexpected model tensor type.");
        std::vector<int64_t> sizes(rank);
        check(api.GetDimensions(info, sizes.data(), rank));
        if (!std::equal(sizes.begin(), sizes.end(), shape.begin())) throw std::runtime_error("Unexpected model tensor size.");
        const OrtMemoryInfo *location = nullptr;
        OrtMemoryInfoDeviceType device;
        check(api.GetTensorMemoryInfo(value.get(), &location));
        api.MemoryInfoGetDeviceType(location, &device);
        if (device != OrtMemoryInfoDeviceType_CPU) throw std::runtime_error("The local model returned an inaccessible tensor.");
        void *data = nullptr;
        check(api.GetTensorMutableData(value.get(), &data));
        auto *p = static_cast<float *>(data);
        size_t count = 1;
        for (const auto size : sizes) count *= size;
        if (!p || !std::all_of(p, p + count, [](float f) { return std::isfinite(f); }))
            throw std::runtime_error("The local model returned invalid pixels.");
        return p;
    }

    // Dawn picks the Vulkan adapter. Callers check results against CPU on first use.
    Handle<OrtSessionOptions> vulkan() {
#if defined(_WIN32)
        // The plugin EP ships as a DLL on Windows, and the API takes wide paths.
        const char *plugin = "onnxruntime_providers_webgpu.dll";
        const std::string pluginPath = directory + plugin;
        const int wide = MultiByteToWideChar(CP_UTF8, 0, pluginPath.c_str(), -1, nullptr, 0);
        std::wstring widePlugin(wide > 0 ? wide - 1 : 0, L'\0');
        if (wide > 1) MultiByteToWideChar(CP_UTF8, 0, pluginPath.c_str(), -1, widePlugin.data(), wide);
        check(api.RegisterExecutionProviderLibrary(env.get(), "webgpu", widePlugin.c_str()));
#else
        const char *plugin = "libonnxruntime_providers_webgpu.so";
        check(api.RegisterExecutionProviderLibrary(env.get(), "webgpu",
              (directory + plugin).c_str()));
#endif
        const OrtEpDevice *const *devices = nullptr;
        size_t count = 0;
        check(api.GetEpDevices(env.get(), &devices, &count));
        for (size_t i = 0; i < count; ++i) {
            const char *name = api.EpDevice_EpName(devices[i]);
            if (!name || std::string(name) != "WebGpuExecutionProvider") continue;
            OrtSessionOptions *copy = nullptr;
            check(api.CloneSessionOptions(options.get(), &copy));
            Handle<OrtSessionOptions> accelerated(copy, api.ReleaseSessionOptions);
            const char *keys[] = {"ep.webgpuexecutionprovider.dawnBackendType"};
            const char *values[] = {"Vulkan"};
            check(api.SessionOptionsAppendExecutionProvider_V2(copy, env.get(), devices + i, 1, keys, values, 1));
            return accelerated;
        }
        throw std::runtime_error("No Vulkan inference device.");
    }

    OnnxModel(const OrtApi &api, const std::string &path, const std::string &gpu)
        : api(api), env(nullptr, api.ReleaseEnv), options(nullptr, api.ReleaseSessionOptions),
          memory(nullptr, api.ReleaseMemoryInfo), directory(path), gpu(gpu) {
        OrtEnv *e = nullptr;
        check(api.CreateEnv(ORT_LOGGING_LEVEL_ERROR, "OmaImage", &e));
        env.reset(e);
        OrtMemoryInfo *m = nullptr;
        check(api.CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, &m));
        memory.reset(m);
        OrtSessionOptions *o = nullptr;
        check(api.CreateSessionOptions(&o));
        options.reset(o);
        check(api.SetIntraOpNumThreads(o, int(std::clamp(std::thread::hardware_concurrency(), 1u, 6u))));
        check(api.SetInterOpNumThreads(o, 1));
        check(api.AddSessionConfigEntry(o, "session.intra_op.allow_spinning", "0"));
    }
};
} // namespace oma::inference
