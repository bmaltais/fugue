// The ONNX Runtime run of image.find (dino.h has the rest): one phrase's text and the picture to the model's logits and boxes. The caller
// makes the session (device, options, file) and reads the graph; like onnx_image.h this needs onnxruntime_cxx_api.h before it.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "dino.h"
#include "onnx_file.h"
#include "onnx_image.h"

namespace fugue_helper {

struct DinoOutput {
    std::vector<float> logits, boxes;
    std::size_t queries = 0, tokens = 0;
};

// Runs `session` on the picture `input` (side x side) and the phrase's text `ids`; only the inputs the graph declares are fed, as the pack
// does. Throws OnnxOutputError when the outputs are not what the graph check promised.
inline DinoOutput runDino(Ort::Session &session, const OnnxGraph &graph, DinoInput &input, int side, std::vector<int64_t> ids, Ort::RunOptions &run) {
    const Ort::MemoryInfo cpu = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    const int64_t n = int64_t(ids.size());
    std::vector<int64_t> zeros(ids.size(), 0), ones(ids.size(), 1);
    const std::array<int64_t, 4> pixelShape{1, 3, side, side};
    const std::array<int64_t, 3> maskShape{1, side, side};
    const std::array<int64_t, 2> textShape{1, n};
    std::vector<Ort::Float16_t> half;
    std::vector<Ort::Value> values;
    std::vector<const char *> names;
    for (const OnnxValue &declared : graph.inputs) {
        names.push_back(declared.name.c_str());
        if (declared.name == "pixel_values") {
            if (declared.elemType == 10) {
                half.reserve(input.pixels.size());
                for (const float v : input.pixels)
                    half.emplace_back(v);
                values.push_back(Ort::Value::CreateTensor<Ort::Float16_t>(cpu, half.data(), half.size(), pixelShape.data(), pixelShape.size()));
            } else {
                values.push_back(Ort::Value::CreateTensor<float>(cpu, input.pixels.data(), input.pixels.size(), pixelShape.data(), pixelShape.size()));
            }
        } else if (declared.name == "pixel_mask") {
            values.push_back(Ort::Value::CreateTensor<int64_t>(cpu, input.mask.data(), input.mask.size(), maskShape.data(), maskShape.size()));
        } else if (declared.name == "input_ids") {
            values.push_back(Ort::Value::CreateTensor<int64_t>(cpu, ids.data(), ids.size(), textShape.data(), textShape.size()));
        } else if (declared.name == "token_type_ids") {
            values.push_back(Ort::Value::CreateTensor<int64_t>(cpu, zeros.data(), zeros.size(), textShape.data(), textShape.size()));
        } else { // attention_mask: the graph check lets nothing else through
            values.push_back(Ort::Value::CreateTensor<int64_t>(cpu, ones.data(), ones.size(), textShape.data(), textShape.size()));
        }
    }
    const char *outputNames[] = {"logits", "pred_boxes"};
    std::vector<Ort::Value> results = session.Run(run, names.data(), values.data(), values.size(), outputNames, 2);
    const auto floats = [&](Ort::Value &value, const char *name, std::vector<float> &into, std::vector<int64_t> &shape) {
        const Ort::TensorTypeAndShapeInfo info = value.GetTensorTypeAndShapeInfo();
        shape = info.GetShape();
        into.resize(info.GetElementCount());
        if (info.GetElementType() == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) {
            std::memcpy(into.data(), value.GetTensorData<float>(), into.size() * sizeof(float));
        } else if (info.GetElementType() == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16) {
            const Ort::Float16_t *values16 = value.GetTensorData<Ort::Float16_t>();
            for (std::size_t i = 0; i < into.size(); ++i)
                into[i] = values16[i].ToFloat();
        } else {
            throw OnnxOutputError(std::string("its output \"") + name + "\" is not float");
        }
    };
    DinoOutput out;
    std::vector<int64_t> logitsShape, boxesShape;
    floats(results[0], "logits", out.logits, logitsShape);
    floats(results[1], "pred_boxes", out.boxes, boxesShape);
    if (logitsShape.size() != 3 || logitsShape[0] != 1 || logitsShape[1] < 1 || logitsShape[2] < 1 || boxesShape.size() != 3 || boxesShape[0] != 1 ||
        boxesShape[1] != logitsShape[1] || boxesShape[2] != 4)
        throw OnnxOutputError("its logits are not [1, queries, tokens] with a box [1, queries, 4] each");
    out.queries = std::size_t(logitsShape[1]);
    out.tokens = std::size_t(logitsShape[2]);
    return out;
}

} // namespace fugue_helper
