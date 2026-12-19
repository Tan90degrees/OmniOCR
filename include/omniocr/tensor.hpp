#pragma once
#include "omniocr/core.hpp"

namespace omniocr {
struct Tensor {
    std::string name;
    std::vector<int64_t> shape;
    // Float tensors; V4 also uses small integer counts and query IDs converted to float.
    std::vector<float> data;
};
class TensorEngine {
public:
    virtual ~TensorEngine() = default;
    virtual std::vector<Tensor> run(const std::vector<Tensor>&) = 0;
    // 0 denotes a dynamic leading batch dimension; a positive value is fixed.
    virtual size_t fixed_batch_size() const { return 0; }
};
std::unique_ptr<TensorEngine> make_onnx_engine(const Json&);
std::unique_ptr<TensorEngine> make_acl_engine(const Json&, size_t instance);
std::unique_ptr<Model> make_local_model(const Json&, std::unique_ptr<TensorEngine>);
std::vector<Tensor> preprocess(const Image&, const Json&);
Json decode_tensors(const std::vector<Tensor>&, const Image&, const Json&);
} // namespace omniocr
