#pragma once

// Internal helper of model.cpp, declared here for its tests. Not an installed
// header.

#include "chat.h"
#include "model.h"
#include "sampling.h"

namespace agent_cpp {

/// Builds the sampler for one chat turn: the sampling settings of
/// @p config together with the grammar the chat template derived for the
/// turn, which is the model's tool-call format. The grammar is wired the way
/// llama.cpp's server wires it.
/// @param model its vocabulary turns the grammar triggers and the reasoning
///        tags into tokens
/// @param params result of common_chat_templates_apply() for the turn
/// @throws agent_cpp::ModelError if llama.cpp rejects the grammar or its
///         triggers
common_sampler_ptr
init_turn_sampler(const llama_model* model,
                  const ModelConfig& config,
                  const common_chat_params& params);

} // namespace agent_cpp
