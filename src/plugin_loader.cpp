#include "omniocr/plugins.hpp"
#include "omniocr/plugin_abi.h"
#include "http_plugin.hpp"
#include <dlfcn.h>
#include <cstddef>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <stdexcept>

namespace omniocr {
std::vector<Box> parse_doclayout_v3(const Json&, const Json&, int, int);
namespace {
struct SharedLibrary {
    void* handle = nullptr;
    const omniocr_plugin_api_v1* api = nullptr;
    const omniocr_plugin_api_v2* api_v2 = nullptr;
    ~SharedLibrary() { if (handle) dlclose(handle); }
};
std::map<std::string, std::shared_ptr<SharedLibrary>>& libraries() {
    static std::map<std::string,std::shared_ptr<SharedLibrary>> result; return result;
}
auto& http_plugins() {
    static std::map<std::string, std::shared_ptr<SharedLibrary>> result;
    return result;
}
std::mutex& library_mutex() { static std::mutex result; return result; }
class Instance {
    std::shared_ptr<SharedLibrary> library_;
    void* handle_ = nullptr;
    std::mutex mutex_;
public:
    Instance(std::shared_ptr<SharedLibrary> library, const Json& config, size_t index)
        : library_(std::move(library)) {
        const auto payload=config.dump();
        handle_=library_->api->create(payload.data(),payload.size(),index);
        if (!handle_) throw std::runtime_error("plugin instance creation failed: "+
                                                   std::string(library_->api->plugin_id));
    }
    ~Instance() { if (handle_) library_->api->destroy(handle_); }
    bool supports_batch() const { return library_->api_v2 != nullptr; }
    Json execute(const Json& input, bool batch = false) {
        std::lock_guard<std::mutex> guard(mutex_);
        if (batch && !supports_batch()) throw std::runtime_error("plugin does not support batch inference");
        const auto request=input.dump();
        char* output=nullptr; size_t length=0;
        char* error=nullptr; size_t error_length=0;
        struct Release {
            const omniocr_plugin_api_v1* api; void* instance;
            char*& output; char*& error;
            ~Release() {
                if (output) api->release(instance,output);
                if (error && error!=output) api->release(instance,error);
            }
        } cleanup{library_->api,handle_,output,error};
        const auto call=batch?library_->api_v2->execute_batch:library_->api->execute;
        const int rc=call(handle_,request.data(),request.size(),
                                          &output,&length,&error,&error_length);
        constexpr size_t limit=32u*1024u*1024u;
        if (length>limit || error_length>4096) throw std::runtime_error("plugin response exceeds size cap");
        if (rc!=0) {
            const std::string details=error && error_length
                ? std::string(error,error_length) : "unknown error";
            throw std::runtime_error("plugin execution failed: "+details);
        }
        if (!output) throw std::runtime_error("plugin returned empty response buffer");
        return Json::parse(output,output+length);
    }
};
class DynamicModel final : public Model {
    std::unique_ptr<Instance> instance_;
public:
    DynamicModel(std::shared_ptr<SharedLibrary> library,const Json& config,size_t index)
        : instance_(std::make_unique<Instance>(std::move(library),config,index)) {}
    Json infer(const Image& image,const std::string& prompt) override {
        return instance_->execute({{"image","data:image/png;base64,"+base64(image.png())},
                                    {"width",image.width},{"height",image.height},{"prompt",prompt}});
    }
    bool supports_batch() const override { return instance_->supports_batch(); }
    std::vector<Json> infer_batch(const std::vector<BatchInput>& inputs) override {
        Json requests = Json::array();
        for (const auto& item : inputs) {
            if (!item.image) throw std::runtime_error("null batch image");
            requests.push_back({{"image","data:image/png;base64,"+base64(item.image->png())},
                {"width",item.image->width},{"height",item.image->height},{"prompt",item.prompt}});
        }
        const auto response=instance_->execute({{"requests",std::move(requests)}},true);
        const auto& results=response.at("results");
        if (!results.is_array() || results.size()!=inputs.size())
            throw std::runtime_error("plugin batch response count mismatch");
        return results.get<std::vector<Json>>();
    }
};
void install(const std::shared_ptr<SharedLibrary>& library) {
    const std::string id=library->api->plugin_id;
    const std::string kind=library->api->kind;
    if (id.empty() || id.size()>128) throw std::runtime_error("invalid plugin identifier");
    if (kind=="http_request") {
        if (!http_plugins().emplace(id, library).second)
            throw std::runtime_error("duplicate HTTP request plugin: " + id);
    } else if (kind=="backend") {
        register_backend(id,[library](const Json& config,size_t index) {
            return std::make_unique<DynamicModel>(library,config,index);
        });
    } else if (kind=="layout") {
        auto instance=std::make_shared<Instance>(library,Json::object(),0);
        register_layout_adapter(id,[instance,id](const Json& response,const Json& settings,int w,int h) {
            const auto normalized=instance->execute({{"response",response},{"settings",settings},
                                                       {"width",w},{"height",h}});
            // External layout plugin returns the common Paddle-style region shape
            // containing label/coordinate/polygon_points/order; not raw tensor heads.
            Json context=settings;
            context["adapter"]=id;
            return parse_doclayout_v3(normalized,context,w,h);
        });
    } else if (kind=="recognition") {
        auto instance=std::make_shared<Instance>(library,Json::object(),0);
        register_recognition_adapter(id,[instance](const Json& response,const Json& settings) {
            auto result=instance->execute({{"response",response},{"settings",settings}});
            return RecognitionResult{result.at("text").get<std::string>(),
                result.value("raw_text",std::string{})};
        });
    } else throw std::runtime_error("unsupported plugin kind: "+kind);
}
} // namespace
bool has_http_plugin(const std::string& id, bool batch) {
    std::lock_guard<std::mutex> guard(library_mutex());
    auto it = http_plugins().find(id);
    return it != http_plugins().end() && (!batch || it->second->api_v2);
}
HttpPlugin make_http_plugin(const Json& config, size_t index) {
    std::shared_ptr<SharedLibrary> library;
    {
        std::lock_guard<std::mutex> guard(library_mutex());
        library = http_plugins().at(config.at("request_plugin").get<std::string>());
    }
    auto instance = std::make_shared<Instance>(std::move(library), config, index);
    return [instance](const Json& input, bool batch) { return instance->execute(input, batch); };
}
void load_plugins(const Json& config) {
    if (!config.contains("plugins")) return;
    const auto& declared=config.at("plugins");
    if (!declared.is_array()) throw std::runtime_error("plugins must be an array");
    std::lock_guard<std::mutex> guard(library_mutex());
    for (const auto& item:declared) {
        const auto expected=item.at("id").get<std::string>();
        const auto library_path=fs::canonical(item.at("library").get<std::string>()).string();
        auto existing=libraries().find(library_path);
        if (existing!=libraries().end()) {
            if (expected!=existing->second->api->plugin_id)
                throw std::runtime_error("plugin ID does not match previously loaded library");
            continue;
        }
        auto library=std::make_shared<SharedLibrary>();
        library->handle=dlopen(library_path.c_str(),RTLD_NOW|RTLD_LOCAL);
        if (!library->handle) {
            const char* reason=dlerror();
            throw std::runtime_error("cannot load plugin library: "+std::string(reason?reason:"unknown"));
        }
        auto entry_v2=reinterpret_cast<omniocr_plugin_entry_v2_fn>(
            dlsym(library->handle,"omniocr_plugin_entry_v2"));
        if (entry_v2) {
            library->api_v2=entry_v2();
            if (!library->api_v2 || library->api_v2->base.abi_version!=OMNIOCR_PLUGIN_ABI_V2 ||
                library->api_v2->base.struct_size<sizeof(omniocr_plugin_api_v2) ||
                !library->api_v2->execute_batch)
                throw std::runtime_error("incompatible batch plugin ABI v2");
            library->api=&library->api_v2->base;
        } else {
            auto entry=reinterpret_cast<omniocr_plugin_entry_v1_fn>(
                dlsym(library->handle,"omniocr_plugin_entry_v1"));
            if (!entry) throw std::runtime_error("plugin missing omniocr_plugin_entry_v1/v2");
            library->api=entry();
        }
        const auto api=library->api;
        if (!api || api->abi_version!=(library->api_v2 ? OMNIOCR_PLUGIN_ABI_V2 : OMNIOCR_PLUGIN_ABI_V1) ||
            api->struct_size<sizeof(omniocr_plugin_api_v1))
            throw std::runtime_error("incompatible plugin ABI");
        if (!api->plugin_id || !api->kind || expected!=api->plugin_id ||
            !api->create || !api->execute || !api->release || !api->destroy)
            throw std::runtime_error("invalid plugin descriptor or mismatched ID");
        install(library);
        libraries().emplace(library_path,std::move(library));
    }
}
} // namespace omniocr
