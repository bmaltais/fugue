// BERT uncased's vocabulary (bert-base-uncased, Apache-2.0; the Find by Text pack's vocab.txt), one token a line, compiled into the helper
// (CMakeLists.txt makes bert_vocab_data.cpp from src/data/bert-base-uncased-vocab.txt) so that a host needs no file beside the binary.
#pragma once

#include <cstddef>

namespace fugue_helper {

extern const char kBertUncasedVocab[];
extern const std::size_t kBertUncasedVocabSize;

} // namespace fugue_helper
