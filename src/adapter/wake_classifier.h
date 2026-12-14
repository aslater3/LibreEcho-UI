#ifndef LIBREECHO_WAKE_CLASSIFIER_H
#define LIBREECHO_WAKE_CLASSIFIER_H

#include <cstddef>
#include <string>
#include <vector>

/*
 * The openWakeWord word classifier (alexa_v0.1.onnx, and any owner-trained
 * replacement) is a small fully connected network: Flatten, then Gemm layers
 * with Relu between them, ending in Sigmoid.  src/wake_model.c already refuses
 * classifiers using any other operator, so the detector evaluates that graph
 * directly from the ONNX file instead of linking a general ONNX runtime for
 * roughly 0.2 MFLOP per 80 ms block.
 *
 * Only what the contract allows is accepted: the four operators, float32
 * initializers stored inline (raw_data or float_data), Gemm with transA=0,
 * one graph input and one graph output of a single value.  Anything else is
 * refused at load with a reason, so a bad owner model falls back to stock.
 */
namespace libreecho {

class WakeClassifier {
public:
    /* Throws std::runtime_error with a reason when the file is refused. */
    WakeClassifier(const std::string &path, std::size_t input_elements);

    /* input holds input_elements floats; returns the raw sigmoid output. */
    float Run(const float *input);

private:
    struct Layer {
        enum Kind { kGemm, kRelu, kSigmoid } kind;
        std::size_t inputs = 0;
        std::size_t outputs = 0;
        bool transposed = false;
        float alpha = 1.0f;
        float beta = 1.0f;
        std::vector<float> weight;  /* outputs x inputs, row major */
        std::vector<float> bias;    /* outputs, or empty */
    };

    std::vector<Layer> layers_;
    std::vector<float> a_;
    std::vector<float> b_;
};

}  // namespace libreecho

#endif
