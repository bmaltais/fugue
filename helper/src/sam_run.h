// The two ONNX Runtime runs of image.segment (sam.h has the rest): the encoder's, a picture to its embeddings, and the decoder's,
// embeddings and one object's prompts to logit maps and their IoUs. The caller makes the sessions (device, options, file) and reads the
// graphs; like onnx_image.h this needs onnxruntime_cxx_api.h before it.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "onnx_image.h"
#include "onnx_file.h"
#include "sam.h"

namespace fugue_helper {

// The encoder's run on `chw` ([3][height][width] floats; float16 when its input is): every output, as bytes in its own element type.
inline SamEmbedding runSamEncoder(Ort::Session &session, const OnnxGraph &graph, const std::vector<float> &chw, int height, int width, Ort::RunOptions &run) {
    const OnnxValue &input = graph.inputs.front();
    const std::array<int64_t, 4> shape{1, 3, height, width};
    const Ort::MemoryInfo cpu = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    std::vector<Ort::Float16_t> half;
    std::vector<float> floats = chw;
    Ort::Value tensor{nullptr};
    if (input.elemType == 10) {
        half.reserve(floats.size());
        for (const float v : floats)
            half.emplace_back(v);
        tensor = Ort::Value::CreateTensor<Ort::Float16_t>(cpu, half.data(), half.size(), shape.data(), shape.size());
    } else {
        tensor = Ort::Value::CreateTensor<float>(cpu, floats.data(), floats.size(), shape.data(), shape.size());
    }
    std::vector<const char *> outputNames;
    for (const OnnxValue &output : graph.outputs)
        outputNames.push_back(output.name.c_str());
    const char *inputNames[] = {input.name.c_str()};
    std::vector<Ort::Value> results = session.Run(run, inputNames, &tensor, 1, outputNames.data(), outputNames.size());
    SamEmbedding embedding;
    for (std::size_t i = 0; i < results.size(); ++i) {
        const Ort::TensorTypeAndShapeInfo info = results[i].GetTensorTypeAndShapeInfo();
        const int type = int(info.GetElementType());
        if (type != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT && type != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16)
            throw OnnxOutputError("its output \"" + graph.outputs[i].name + "\" is not float");
        SamTensor t;
        t.name = graph.outputs[i].name;
        t.elemType = type == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT ? 1 : 10;
        t.shape = info.GetShape();
        t.bytes.resize(info.GetElementCount() * (t.elemType == 1 ? 4 : 2));
        std::memcpy(t.bytes.data(), results[i].GetTensorRawData(), t.bytes.size());
        embedding.push_back(std::move(t));
    }
    return embedding;
}

// The decoder's run for one object: `coords` ([1, n, 2], flat) and `labels` ([1, n]) beside the embeddings it names, an empty previous
// mask (mask_input zeros, has_mask_input 0). The first two outputs are the logit maps [1, n, h, w] and the IoUs (n values).
inline SamDecoded runSamDecoder(Ort::Session &session, const OnnxGraph &graph, const SamEmbedding &embedding, std::vector<float> coords,
                                std::vector<float> labels, Ort::RunOptions &run) {
    const Ort::MemoryInfo cpu = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    const int64_t points = int64_t(labels.size());
    const std::array<int64_t, 3> coordsShape{1, points, 2};
    const std::array<int64_t, 2> labelsShape{1, points};
    const std::array<int64_t, 4> previousShape{1, 1, 256, 256};
    const std::array<int64_t, 1> hasShape{1};
    std::vector<float> previous(std::size_t(256) * 256, 0.0f), has{0.0f};
    std::vector<Ort::Value> values;
    std::vector<const char *> names;
    for (const OnnxValue &input : graph.inputs) {
        names.push_back(input.name.c_str());
        if (input.name == "point_coords") {
            values.push_back(Ort::Value::CreateTensor<float>(cpu, coords.data(), coords.size(), coordsShape.data(), coordsShape.size()));
        } else if (input.name == "point_labels") {
            values.push_back(Ort::Value::CreateTensor<float>(cpu, labels.data(), labels.size(), labelsShape.data(), labelsShape.size()));
        } else if (input.name == "mask_input") {
            values.push_back(Ort::Value::CreateTensor<float>(cpu, previous.data(), previous.size(), previousShape.data(), previousShape.size()));
        } else if (input.name == "has_mask_input") {
            values.push_back(Ort::Value::CreateTensor<float>(cpu, has.data(), has.size(), hasShape.data(), hasShape.size()));
        } else {
            const SamTensor *found = nullptr;
            for (const SamTensor &t : embedding)
                if (t.name == input.name)
                    found = &t;
            if (!found)
                throw OnnxOutputError("the encoder gave no \"" + input.name + "\"");
            // The run only reads its inputs: the kept bytes are not copied for each click.
            values.push_back(Ort::Value::CreateTensor(cpu, const_cast<uint8_t *>(found->bytes.data()), found->bytes.size(), found->shape.data(),
                                                      found->shape.size(),
                                                      found->elemType == 10 ? ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16 : ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT));
        }
    }
    const char *outputNames[] = {graph.outputs[0].name.c_str(), graph.outputs[1].name.c_str()};
    std::vector<Ort::Value> results = session.Run(run, names.data(), values.data(), values.size(), outputNames, 2);
    const auto floats = [&](Ort::Value &value, const std::string &name, std::vector<float> &into, std::vector<int64_t> &shape) {
        const Ort::TensorTypeAndShapeInfo info = value.GetTensorTypeAndShapeInfo();
        shape = info.GetShape();
        into.resize(info.GetElementCount());
        if (info.GetElementType() == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) {
            std::memcpy(into.data(), value.GetTensorData<float>(), into.size() * sizeof(float));
        } else if (info.GetElementType() == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16) {
            const Ort::Float16_t *half = value.GetTensorData<Ort::Float16_t>();
            for (std::size_t i = 0; i < into.size(); ++i)
                into[i] = half[i].ToFloat();
        } else {
            throw OnnxOutputError("its output \"" + name + "\" is not float");
        }
    };
    SamDecoded decoded;
    std::vector<int64_t> maskShape, scoreShape;
    floats(results[0], graph.outputs[0].name, decoded.masks, maskShape);
    floats(results[1], graph.outputs[1].name, decoded.scores, scoreShape);
    if (maskShape.size() != 4 || maskShape[0] != 1 || maskShape[1] < 1 || maskShape[2] < 1 || maskShape[3] < 1 ||
        std::size_t(maskShape[1]) != decoded.scores.size())
        throw OnnxOutputError("its masks are not [1, n, height, width] with one score each");
    decoded.count = int(maskShape[1]);
    decoded.height = int(maskShape[2]);
    decoded.width = int(maskShape[3]);
    return decoded;
}

} // namespace fugue_helper
