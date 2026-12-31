#include "model.h"
#include "chat.h"
#include "error.h"
#include "sampler_chain.h"
#include "sampling.h"
#include "tool_call_id.h"
#include "turn_sampler.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <nlohmann/json.hpp>
#include <sstream>

namespace agent_cpp {

std::string
load_grammar_file(const std::string& grammar_path)
{
    std::ifstream file(grammar_path);
    if (!file) {
        throw ModelError("failed to open grammar file '" + grammar_path + "'");
    }

    std::ostringstream contents;
    contents << file.rdbuf();

    std::string grammar = contents.str();
    if (grammar.empty()) {
        throw ModelError("grammar file '" + grammar_path + "' is empty");
    }
    return grammar;
}

std::shared_ptr<ModelWeights>
ModelWeights::create(const std::string& model_path)
{
    std::shared_ptr<ModelWeights> weights(new ModelWeights());

    ggml_backend_load_all();

    llama_model_params model_params = llama_model_default_params();
    weights->model_ =
      llama_model_load_from_file(model_path.c_str(), model_params);
    if (weights->model_ == nullptr) {
        throw ModelError("unable to load model from '" + model_path + "'");
    }

    auto tmpls = common_chat_templates_init(weights->model_,
                                            /* chat_template_override */ "");
    if (!tmpls) {
        throw ModelError("failed to initialize chat templates");
    }
    weights->templates_ =
      std::shared_ptr<common_chat_templates>(std::move(tmpls));

    return weights;
}

ModelWeights::~ModelWeights()
{
    if (model_ != nullptr) {
        llama_model_free(model_);
    }
}

std::shared_ptr<Model>
Model::create(const std::string& model_path, const ModelConfig& model_config)
{
    auto weights = ModelWeights::create(model_path);
    return create_with_weights(std::move(weights), model_config);
}

std::shared_ptr<Model>
Model::create_with_weights(std::shared_ptr<ModelWeights> weights,
                           const ModelConfig& model_config)
{
    std::shared_ptr<Model> model(new Model());
    model->weights_ = std::move(weights);
    model->initialize_context(model_config);
    return model;
}

Model::~Model()
{
    if (sampler_ != nullptr) {
        llama_sampler_free(sampler_);
    }
    if (ctx_ != nullptr) {
        llama_free(ctx_);
    }
    for (llama_adapter_lora* lora : loras_) {
        llama_adapter_lora_free(lora);
    }
    // weights_ is automatically released when ref count drops to zero
}

Model::Model(Model&& other) noexcept
  : weights_(std::move(other.weights_))
  , ctx_(other.ctx_)
  , sampler_(other.sampler_)
  , grammar_sampler_(other.grammar_sampler_)
  , loras_(std::move(other.loras_))
  , processed_tokens_(std::move(other.processed_tokens_))
  , n_past_(other.n_past_)
  , config_(other.config_)
{
    other.ctx_ = nullptr;
    other.sampler_ = nullptr;
    other.grammar_sampler_ = nullptr;
    other.n_past_ = 0;
}

Model&
Model::operator=(Model&& other) noexcept
{
    if (this != &other) {
        if (sampler_ != nullptr) {
            llama_sampler_free(sampler_);
        }
        if (ctx_ != nullptr) {
            llama_free(ctx_);
        }
        for (llama_adapter_lora* lora : loras_) {
            llama_adapter_lora_free(lora);
        }

        weights_ = std::move(other.weights_);
        ctx_ = other.ctx_;
        sampler_ = other.sampler_;
        grammar_sampler_ = other.grammar_sampler_;
        loras_ = std::move(other.loras_);
        processed_tokens_ = std::move(other.processed_tokens_);
        n_past_ = other.n_past_;
        config_ = other.config_;

        other.ctx_ = nullptr;
        other.sampler_ = nullptr;
        other.grammar_sampler_ = nullptr;
        other.n_past_ = 0;
    }
    return *this;
}

common_sampler_ptr
init_turn_sampler(const llama_model* model,
                  const ModelConfig& config,
                  const common_chat_params& params)
{
    const llama_vocab* vocab = llama_model_get_vocab(model);

    common_params_sampling sampling;
    // The samplers of the chain initialize_context() builds, in its order
    sampling.samplers = { COMMON_SAMPLER_TYPE_TOP_K,
                          COMMON_SAMPLER_TYPE_TOP_P,
                          COMMON_SAMPLER_TYPE_MIN_P,
                          COMMON_SAMPLER_TYPE_TEMPERATURE };
    sampling.top_k = config.top_k;
    sampling.top_p = config.top_p;
    sampling.min_p = config.min_p;
    sampling.min_keep = 1;
    sampling.temp = config.temp;
    sampling.seed = config.seed;

    sampling.grammar = { COMMON_GRAMMAR_TYPE_TOOL_CALLS, params.grammar };
    sampling.grammar_lazy = params.grammar_lazy;
    sampling.generation_prompt = params.generation_prompt;

    try {
        common_sampling_add_preserved_tokens(
          sampling, vocab, params.preserved_tokens);
        common_sampling_add_grammar_triggers(
          sampling, vocab, params.grammar_triggers);
        // With the reasoning tags, a lazy grammar stays dormant while the
        // model reasons: a tool-call tag written there triggers nothing.
        if (!params.thinking_end_tags.empty()) {
            sampling.reasoning_budget_start =
              common_tokenize(vocab,
                              params.thinking_start_tag,
                              false,
                              /* parse_special */ true);
            for (const std::string& tag : params.thinking_end_tags) {
                if (!tag.empty()) {
                    sampling.reasoning_budget_end.push_back(common_tokenize(
                      vocab, tag, false, /* parse_special */ true));
                }
            }
        }
        return common_sampler_ptr(common_sampler_init(model, sampling));
    } catch (const std::exception& e) {
        throw ModelError(
          std::string("failed to set up the chat template's grammar: ") +
          e.what());
    }
}

llama_sampler*
init_sampler_chain(const llama_vocab* vocab,
                   const ModelConfig& config,
                   llama_sampler*& grammar_sampler)
{
    grammar_sampler = nullptr;
    llama_sampler* chain =
      llama_sampler_chain_init(llama_sampler_chain_default_params());

    // common_sampler does this for the sampler of a chat turn.
    int32_t n_suppress = 0;
    const llama_token* suppress =
      llama_vocab_get_suppress_tokens(vocab, &n_suppress);
    if (n_suppress > 0) {
        std::vector<llama_logit_bias> bias;
        bias.reserve(n_suppress);
        for (int32_t i = 0; i < n_suppress; i++) {
            bias.push_back({ suppress[i], -INFINITY });
        }
        llama_sampler_chain_add(
          chain,
          llama_sampler_init_logit_bias(
            llama_vocab_n_tokens(vocab), n_suppress, bias.data()));
    }

    if (!config.grammar.empty()) {
        grammar_sampler = llama_sampler_init_grammar(
          vocab, config.grammar.c_str(), config.grammar_root.c_str());
        if (grammar_sampler == nullptr) {
            llama_sampler_free(chain);
            throw ModelError("failed to parse GBNF grammar (root rule '" +
                             config.grammar_root + "')");
        }
        // Add grammar before the rest of the sampler chain
        llama_sampler_chain_add(chain, grammar_sampler);
    }

    llama_sampler_chain_add(chain, llama_sampler_init_top_k(config.top_k));
    llama_sampler_chain_add(chain, llama_sampler_init_top_p(config.top_p, 1));
    llama_sampler_chain_add(chain, llama_sampler_init_min_p(config.min_p, 1));
    llama_sampler_chain_add(chain, llama_sampler_init_temp(config.temp));
    llama_sampler_chain_add(chain, llama_sampler_init_dist(config.seed));
    return chain;
}

void
Model::initialize_context(const ModelConfig& model_config)
{
    config_ = model_config;

    llama_context_params ctx_params = llama_context_default_params();
    ctx_params.n_ctx = model_config.n_ctx;
    ctx_params.n_batch = model_config.n_batch;
    ctx_params.n_threads = model_config.n_threads;
    ctx_params.n_threads_batch = model_config.n_threads_batch;
    ctx_params.type_k = model_config.cache_type_k;
    ctx_params.type_v = model_config.cache_type_v;

    ctx_ = llama_init_from_model(weights_->get_model(), ctx_params);
    if (ctx_ == nullptr) {
        throw ModelError("failed to create llama context");
    }

    if (!model_config.loras.empty()) {
        std::vector<float> scales;
        scales.reserve(model_config.loras.size());
        for (const LoraAdapterConfig& lora_config : model_config.loras) {
            llama_adapter_lora* lora = llama_adapter_lora_init(
              weights_->get_model(), lora_config.path.c_str());
            if (lora == nullptr) {
                throw ModelError("failed to load LoRA adapter '" +
                                 lora_config.path + "'");
            }
            loras_.push_back(lora);
            scales.push_back(lora_config.scale);
        }
        if (llama_set_adapters_lora(
              ctx_, loras_.data(), loras_.size(), scales.data()) != 0) {
            throw ModelError("failed to apply LoRA adapters to context");
        }
    }

    // grammar_sampler_ is a non-owning reference into the chain, kept so the
    // grammar can be reset between turns
    sampler_ =
      init_sampler_chain(weights_->get_vocab(), model_config, grammar_sampler_);
}

std::vector<llama_token>
Model::tokenize(const std::string& prompt) const
{
    const llama_vocab* vocab = weights_->get_vocab();
    // A prompt is rendered and tokenized whole on every turn, so it always
    // gets the special tokens the vocabulary adds (BOS). It then starts with
    // the same tokens as the prompt already in the KV cache, whose common
    // prefix generate_from_tokens() reuses.
    const bool ADD_SPECIAL = true;

    const int N_PROMPT_TOKENS = -llama_tokenize(
      vocab, prompt.c_str(), prompt.size(), nullptr, 0, ADD_SPECIAL, true);
    std::vector<llama_token> prompt_tokens(N_PROMPT_TOKENS);
    if (llama_tokenize(vocab,
                       prompt.c_str(),
                       prompt.size(),
                       prompt_tokens.data(),
                       prompt_tokens.size(),
                       ADD_SPECIAL,
                       true) < 0) {
        return {}; // Return empty vector on failure
    }
    return prompt_tokens;
}

namespace {

/// Parses a response with the PEG parser derived from the chat template. An
/// empty parser is treated by common_chat_peg_parse() as a pure-content one.
/// Without a vocab the generation prompt is plain text, like a response that
/// carries no token ids.
common_chat_msg
parse_with_parser(const common_peg_arena& parser,
                  const common_chat_params& params,
                  const common_chat_input& response,
                  const llama_vocab* vocab,
                  std::optional<common_chat_format> format_override)
{
    common_chat_parser_params syntax;
    // Use explicitly configured format, or fall back to auto-detected format.
    // Note that the format only selects the mapper; the PEG parser below is
    // what actually drives parsing.
    syntax.format = format_override.value_or(params.format);
    // The parser is derived from the chat template together with the
    // generation prompt it was built against, and parsing needs both
    // (ggml-org/llama.cpp#18675). Without them tool calls stay as raw text.
    // The parser matches a special token only where the input carries its
    // token id (ggml-org/llama.cpp#29307), so the generation prompt is
    // tokenized like the response was.
    syntax.generation_prompt =
      vocab != nullptr
        ? common_chat_input_tokenize(vocab, params.generation_prompt)
        : common_chat_input(params.generation_prompt);

    try {
        auto parsed_msg =
          common_chat_peg_parse(parser, response, false, syntax);
        parsed_msg.role = "assistant";
        // A tool result names the call it answers by its id, and some chat
        // templates refuse to render a call or a result without one.
        for (common_chat_tool_call& tool_call : parsed_msg.tool_calls) {
            if (tool_call.id.empty()) {
                tool_call.id = new_tool_call_id();
            }
        }
        return parsed_msg;
    } catch (const std::exception& e) {
        // llama.cpp throws plain std::runtime_error when the output does not
        // match the template's format; surface it as a library error so
        // callers can catch it alongside the rest of agent.cpp.
        throw ModelError(std::string("failed to parse model response: ") +
                         e.what());
    }
}

}

common_chat_params
apply_chat_template(const common_chat_templates* templates,
                    const std::vector<common_chat_msg>& messages,
                    const std::vector<common_chat_tool>& tools,
                    const ModelConfig& config,
                    bool add_generation_prompt)
{
    common_chat_templates_inputs inputs;
    inputs.messages = messages;
    inputs.tools = tools;
    inputs.tool_choice = COMMON_CHAT_TOOL_CHOICE_AUTO;
    inputs.add_generation_prompt = add_generation_prompt;
    inputs.enable_thinking = config.enable_thinking;
    // The parser moves the model's reasoning into reasoning_content. That
    // includes a reasoning block the template itself opens or closes in the
    // generation prompt.
    inputs.reasoning_format = COMMON_REASONING_FORMAT_AUTO;
    // llama-server's default: a response can hold several tool calls when the
    // template can write them back into the prompt.
    inputs.parallel_tool_calls = common_chat_templates_get_caps(templates)
                                   .at("supports_parallel_tool_calls")
                                   .get<bool>();

    return common_chat_templates_apply(templates, inputs);
}

common_chat_msg
Model::generate(const std::vector<common_chat_msg>& messages,
                const std::vector<common_chat_tool>& tools,
                const ResponseCallback& callback)
{
    auto params =
      apply_chat_template(weights_->get_templates(), messages, tools, config_);

    // Tokenize the prompt
    std::vector<llama_token> prompt_tokens = tokenize(params.prompt.str());
    if (prompt_tokens.empty()) {
        throw ModelError("failed to tokenize prompt");
    }

    // A grammar from ModelConfig already constrains every response through
    // sampler_.
    common_sampler_ptr turn_sampler;
    if (config_.grammar.empty() && !params.grammar.empty()) {
        turn_sampler =
          init_turn_sampler(weights_->get_model(), config_, params);
    }

    common_chat_input response;
    generate_from_tokens(
      prompt_tokens, callback, &response, turn_sampler.get());

    return parse_with_parser(params.parser,
                             params,
                             response,
                             weights_->get_vocab(),
                             config_.chat_format);
}

common_chat_msg
parse_response(const common_chat_params& params,
               const std::string& response,
               std::optional<common_chat_format> format_override)
{
    return parse_with_parser(params.parser,
                             params,
                             common_chat_input(response),
                             /* vocab */ nullptr,
                             format_override);
}

common_chat_msg
parse_response(const common_chat_params& params,
               const common_chat_input& response,
               const llama_vocab* vocab,
               std::optional<common_chat_format> format_override)
{
    return parse_with_parser(
      params.parser, params, response, vocab, format_override);
}

std::string
Model::generate_from_tokens(const std::vector<llama_token>& all_tokens,
                            const ResponseCallback& callback,
                            common_chat_input* output)
{
    return generate_from_tokens(
      all_tokens, callback, output, /* turn_sampler */ nullptr);
}

std::string
Model::generate_from_tokens(const std::vector<llama_token>& all_tokens,
                            const ResponseCallback& callback,
                            common_chat_input* output,
                            common_sampler* turn_sampler)
{
    const llama_vocab* vocab = weights_->get_vocab();
    std::string response{};
    const int n_ctx = llama_n_ctx(ctx_);
    const int n_batch = llama_n_batch(ctx_);

    // Find common prefix length between processed tokens and new tokens
    size_t common_prefix = 0;
    while (common_prefix < processed_tokens_.size() &&
           common_prefix < all_tokens.size() &&
           processed_tokens_[common_prefix] == all_tokens[common_prefix]) {
        common_prefix++;
    }

    // If tokens diverged, clear KV cache from divergence point onwards. A
    // model with recurrent state cannot be rewound to a position inside the
    // sequence: llama_memory_seq_rm() then returns false, so the whole cache
    // is dropped and the prompt decoded from its start.
    if (common_prefix < processed_tokens_.size()) {
        llama_memory_t mem = llama_get_memory(ctx_);
        if (!llama_memory_seq_rm(mem, 0, common_prefix, -1)) {
            llama_memory_clear(mem, /* data */ true);
            common_prefix = 0;
        }
        processed_tokens_.resize(common_prefix);
        n_past_ = common_prefix;
    }

    size_t i = common_prefix;
    while (i < all_tokens.size()) {
        size_t batch_size = std::min(all_tokens.size() - i, (size_t)n_batch);

        if (n_past_ + (int)batch_size > n_ctx) {
            throw ModelError("context size exceeded");
        }

        std::vector<llama_token> batch_tokens(
          all_tokens.begin() + i, all_tokens.begin() + i + batch_size);

        llama_batch batch =
          llama_batch_get_one(batch_tokens.data(), batch_tokens.size());

        if (llama_decode(ctx_, batch) != 0) {
            throw ModelError("failed to decode batch");
        }

        n_past_ += batch_tokens.size();
        processed_tokens_.insert(
          processed_tokens_.end(), batch_tokens.begin(), batch_tokens.end());
        i += batch_size;
    }

    // Reset the grammar sampler before each turn so a finished grammar does
    // not force EOS on the next call.
    if (grammar_sampler_ != nullptr) {
        llama_sampler_reset(grammar_sampler_);
    }

    llama_token new_token_id{};
    while (true) {
        if (turn_sampler != nullptr) {
            new_token_id = common_sampler_sample(turn_sampler, ctx_, -1);
            common_sampler_accept(
              turn_sampler, new_token_id, /* is_generated */ true);
        } else {
            new_token_id = llama_sampler_sample(sampler_, ctx_, -1);
        }

        if (llama_vocab_is_eog(vocab, new_token_id)) {
            break;
        }

        char buf[256];
        int n =
          llama_token_to_piece(vocab, new_token_id, buf, sizeof(buf), 0, true);
        if (n < 0) {
            throw ModelError("failed to convert token to piece");
        }
        std::string piece(buf, n);

        if (callback) {
            callback(piece);
        }
        response += piece;
        if (output != nullptr) {
            output->append(piece, new_token_id);
        }

        if (n_past_ + 1 > n_ctx) {
            throw ModelError("context size exceeded during generation");
        }

        llama_batch batch = llama_batch_get_one(&new_token_id, 1);
        if (llama_decode(ctx_, batch) != 0) {
            throw ModelError("failed to decode token");
        }

        n_past_++;
        processed_tokens_.push_back(new_token_id);
    }

    return response;
}

bool
Model::save_cache(const std::string& cache_path)
{
    return llama_state_save_file(ctx_,
                                 cache_path.c_str(),
                                 processed_tokens_.data(),
                                 processed_tokens_.size());
}

std::vector<llama_token>
Model::load_cache(const std::string& cache_path)
{
    // Start with a reasonable capacity, will be resized based on actual count
    std::vector<llama_token> tokens(llama_n_ctx(ctx_));
    size_t n_token_count_out = 0;

    if (!llama_state_load_file(ctx_,
                               cache_path.c_str(),
                               tokens.data(),
                               tokens.capacity(),
                               &n_token_count_out)) {
        return {};
    }

    tokens.resize(n_token_count_out);
    set_cache_state(tokens);
    return tokens;
}

} // namespace agent_cpp
