#pragma once

// Internal helper of model.cpp, declared here for its tests. Not an installed
// header.

#include "llama.h"
#include "model.h"

namespace agent_cpp {

/// Builds the sampler chain a Model draws from. It rules out the tokens the
/// model marks as never to be sampled (GGUF key
/// tokenizer.ggml.suppress_tokens), applies the GBNF grammar of @p config if
/// it has one, then its top-k, top-p, min-p and temperature settings.
/// @param grammar_sampler receives the grammar sampler, which the chain
///        owns, or nullptr when @p config has no grammar
/// @throws agent_cpp::ModelError if the grammar cannot be parsed
llama_sampler*
init_sampler_chain(const llama_vocab* vocab,
                   const ModelConfig& config,
                   llama_sampler*& grammar_sampler);

} // namespace agent_cpp
