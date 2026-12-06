// One run of an ONNX Runtime session that takes a picture and gives one tensor: what the helper's image ops
// (image.removebg now; segmentation, depth and inpainting next) share. The caller makes the session (device, options, file),
// this builds the input in the model's own element type, runs it and reads the output as floats. It needs
// onnxruntime_cxx_api.h before it: main.cpp has it with ORT_API_MANUAL_INIT, the test (helper/test/onnx_image_test.cpp) links the
// library, and the code is the same in both.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

namespace fugue_helper {

// What the graph's output is not: the caller says model_unsupported with the file's name.
struct OnnxOutputError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct OnnxImageOutput {
    std::vector<float> values;
    std::vector<int64_t> shape;
};

// An output tensor as floats (a float16 one converted) with its shape; OnnxOutputError when it is neither.
inline OnnxImageOutput readOnnxOutput(const Ort::Value &value, const std::string &outputName) {
    const Ort::TensorTypeAndShapeInfo info = value.GetTensorTypeAndShapeInfo();
    OnnxImageOutput out;
    out.shape = info.GetShape();
    const std::size_t count = info.GetElementCount();
    out.values.resize(count);
    if (info.GetElementType() == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) {
        std::memcpy(out.values.data(), value.GetTensorData<float>(), count * sizeof(float));
    } else if (info.GetElementType() == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16) {
        const Ort::Float16_t *values = value.GetTensorData<Ort::Float16_t>();
        for (std::size_t i = 0; i < count; ++i)
            out.values[i] = values[i].ToFloat();
    } else {
        throw OnnxOutputError("its output \"" + outputName + "\" is not float");
    }
    return out;
}

// Runs `session` on `chw` ([3][height][width] floats; float16 when the graph's input `elemType` is 10) and reads the output
// `outputName` as floats. An Ort::Exception from the run is the caller's to say (a cancel terminates `run`).
inline OnnxImageOutput runOnnxImage(Ort::Session &session, const std::string &inputName, int elemType, const std::vector<float> &chw, int height,
                                    int width, const std::string &outputName, Ort::RunOptions &run) {
    const std::array<int64_t, 4> shape{1, 3, height, width};
    const Ort::MemoryInfo cpu = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    std::vector<Ort::Float16_t> half;
    std::vector<float> floats = chw; // CreateTensor does not copy, and wants a mutable buffer
    Ort::Value tensor{nullptr};
    if (elemType == 10) {
        half.reserve(floats.size());
        for (const float v : floats)
            half.emplace_back(v);
        tensor = Ort::Value::CreateTensor<Ort::Float16_t>(cpu, half.data(), half.size(), shape.data(), shape.size());
    } else {
        tensor = Ort::Value::CreateTensor<float>(cpu, floats.data(), floats.size(), shape.data(), shape.size());
    }
    const char *inputNames[] = {inputName.c_str()};
    const char *outputNames[] = {outputName.c_str()};
    std::vector<Ort::Value> results = session.Run(run, inputNames, &tensor, 1, outputNames, 1);
    return readOnnxOutput(results[0], outputName);
}

} // namespace fugue_helper
