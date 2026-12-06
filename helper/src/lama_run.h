// The ONNX Runtime run of image.lama (lama.h has the rest): the picture and the hole to the model's output. The caller makes the session
// (device, options, file) and reads the graph; like onnx_image.h this needs onnxruntime_cxx_api.h before it.
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "lama.h"
#include "onnx_file.h"
#include "onnx_image.h"

namespace fugue_helper {

// Runs `session` on the two inputs (the graph's first takes the picture, its second the hole) and reads its first output as floats.
// Throws OnnxOutputError when the output is not [3][side][side] values. An Ort::Exception from the run is the caller's to say.
inline OnnxImageOutput runLama(Ort::Session &session, const OnnxGraph &graph, LamaInput &input, int side, Ort::RunOptions &run) {
    const Ort::MemoryInfo cpu = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    const std::array<int64_t, 4> imageShape{1, 3, side, side};
    const std::array<int64_t, 4> holeShape{1, 1, side, side};
    std::vector<Ort::Value> values;
    values.push_back(Ort::Value::CreateTensor<float>(cpu, input.image.data(), input.image.size(), imageShape.data(), imageShape.size()));
    values.push_back(Ort::Value::CreateTensor<float>(cpu, input.hole.data(), input.hole.size(), holeShape.data(), holeShape.size()));
    const char *inputNames[] = {graph.inputs[0].name.c_str(), graph.inputs[1].name.c_str()};
    const char *outputNames[] = {graph.outputs.front().name.c_str()};
    std::vector<Ort::Value> results = session.Run(run, inputNames, values.data(), values.size(), outputNames, 1);
    OnnxImageOutput out = readOnnxOutput(results[0], graph.outputs.front().name);
    if (out.values.size() != std::size_t(3) * side * side)
        throw OnnxOutputError("its output has " + std::to_string(out.values.size()) + " values, not 3 x " + std::to_string(side) + " x " +
                              std::to_string(side));
    return out;
}

} // namespace fugue_helper
