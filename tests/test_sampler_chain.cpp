#include "error.h"
#include "gguf.h"
#include "sampler_chain.h"
#include "test_utils.h"
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#ifndef LLAMA_MODELS_DIR
#error "LLAMA_MODELS_DIR must be defined"
#endif

namespace {

// llama.cpp ships the vocabulary of some models without their weights, which
// is all a sampler chain needs.
const std::string VOCABULARY =
  std::string(LLAMA_MODELS_DIR) + "/ggml-vocab-qwen35.gguf";

// Two tokens of that vocabulary; which ones does not matter.
const llama_token LIKELIEST = 1000;
const llama_token SECOND = 2000;

llama_model*
load_vocabulary(const std::string& path)
{
    llama_model_params params = llama_model_default_params();
    params.vocab_only = true;
    llama_model* model = llama_model_load_from_file(path.c_str(), params);
    if (model == nullptr) {
        throw std::runtime_error("failed to load " + path);
    }
    return model;
}

// Writes a copy of the vocabulary whose metadata marks tokens as never to be
// sampled, as the GGUF of some models does.
std::string
write_vocabulary_with_suppressed_tokens(const std::vector<int32_t>& tokens)
{
    gguf_init_params params = { /* no_alloc */ true, /* ctx */ nullptr };
    gguf_context* gguf = gguf_init_from_file(VOCABULARY.c_str(), params);
    if (gguf == nullptr) {
        throw std::runtime_error("failed to read " + VOCABULARY);
    }
    gguf_set_arr_data(gguf,
                      "tokenizer.ggml.suppress_tokens",
                      GGUF_TYPE_INT32,
                      tokens.data(),
                      tokens.size());
    const std::string path = (std::filesystem::temp_directory_path() /
                              "agent_cpp_test_suppress_tokens.gguf")
                               .string();
    const bool written =
      gguf_write_to_file(gguf, path.c_str(), /* only_meta */ true);
    gguf_free(gguf);
    if (!written) {
        throw std::runtime_error("failed to write " + path);
    }
    return path;
}

// Draws a token with the chain a Model would use for this vocabulary, from
// logits that make LIKELIEST the first choice and SECOND the next one.
// ModelConfig's default temperature of 0 makes the draw deterministic.
llama_token
draw(const llama_model* model)
{
    const llama_vocab* vocab = llama_model_get_vocab(model);
    llama_sampler* grammar_sampler = nullptr;
    llama_sampler* chain = agent_cpp::init_sampler_chain(
      vocab, agent_cpp::ModelConfig{}, grammar_sampler);

    const int32_t n_vocab = llama_vocab_n_tokens(vocab);
    std::vector<llama_token_data> candidates(n_vocab);
    for (llama_token id = 0; id < n_vocab; id++) {
        candidates[id] = { id, 0.0F, 0.0F };
    }
    candidates[LIKELIEST].logit = 10.0F;
    candidates[SECOND].logit = 5.0F;
    llama_token_data_array array = {
        candidates.data(), candidates.size(), -1, false
    };
    llama_sampler_apply(chain, &array);
    const llama_token drawn =
      array.selected < 0 ? LLAMA_TOKEN_NULL : array.data[array.selected].id;
    llama_sampler_free(chain);
    return drawn;
}

}

TEST(test_likeliest_token_is_drawn_when_model_suppresses_none)
{
    llama_model* model = load_vocabulary(VOCABULARY);
    const llama_token drawn = draw(model);
    llama_model_free(model);

    ASSERT_EQ(drawn, LIKELIEST);
}

// Models can mark tokens that must never be sampled, such as tokens the
// model was not trained on. llama.cpp leaves it to the sampler to honor that.
TEST(test_token_the_model_suppresses_is_never_drawn)
{
    const std::string path =
      write_vocabulary_with_suppressed_tokens({ LIKELIEST });
    llama_model* model = load_vocabulary(path);
    const llama_token drawn = draw(model);
    llama_model_free(model);
    std::filesystem::remove(path);

    ASSERT_EQ(drawn, SECOND);
}

TEST(test_grammar_of_config_joins_chain)
{
    llama_model* model = load_vocabulary(VOCABULARY);
    agent_cpp::ModelConfig config;
    config.grammar = "start ::= \"yes\" | \"no\"";
    config.grammar_root = "start";

    llama_sampler* grammar_sampler = nullptr;
    llama_sampler* chain = agent_cpp::init_sampler_chain(
      llama_model_get_vocab(model), config, grammar_sampler);
    const bool has_grammar = grammar_sampler != nullptr;
    llama_sampler_free(chain);
    llama_model_free(model);

    ASSERT_TRUE(has_grammar);
}

TEST(test_grammar_that_does_not_parse_throws_model_error)
{
    llama_model* model = load_vocabulary(VOCABULARY);
    agent_cpp::ModelConfig config;
    config.grammar = "root ::= (";

    bool threw = false;
    llama_sampler* grammar_sampler = nullptr;
    try {
        agent_cpp::init_sampler_chain(
          llama_model_get_vocab(model), config, grammar_sampler);
    } catch (const agent_cpp::ModelError&) {
        threw = true;
    }
    llama_model_free(model);

    ASSERT_TRUE(threw);
    ASSERT_TRUE(grammar_sampler == nullptr);
}

int
main()
{
    std::cout << "\n=== Running Sampler Chain Unit Tests ===\n" << std::endl;

    try {
        RUN_TEST(test_likeliest_token_is_drawn_when_model_suppresses_none);
        RUN_TEST(test_token_the_model_suppresses_is_never_drawn);
        RUN_TEST(test_grammar_of_config_joins_chain);
        RUN_TEST(test_grammar_that_does_not_parse_throws_model_error);

        std::cout << "\n=== All tests passed! ✓ ===\n" << std::endl;
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "\n✗ TEST FAILED: " << e.what() << std::endl;
        return 1;
    }
}
