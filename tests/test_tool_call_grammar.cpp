#include "error.h"
#include "test_utils.h"
#include "turn_sampler.h"
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>

#ifndef LLAMA_MODELS_DIR
#error "LLAMA_MODELS_DIR must be defined"
#endif

namespace {

std::string
read_file(const std::string& path)
{
    std::ifstream file(path);
    if (!file) {
        throw std::runtime_error("failed to open " + path);
    }
    std::ostringstream buffer;
    buffer << file.rdbuf();
    return buffer.str();
}

// llama.cpp ships the vocabulary of some models without their weights, which
// is all a sampler needs. A grammar constrains text, so this one vocabulary
// serves every chat template below.
const llama_model*
vocabulary()
{
    static llama_model* model = nullptr;
    if (model == nullptr) {
        llama_model_params params = llama_model_default_params();
        params.vocab_only = true;
        const std::string path =
          std::string(LLAMA_MODELS_DIR) + "/ggml-vocab-qwen35.gguf";
        model = llama_model_load_from_file(path.c_str(), params);
        if (model == nullptr) {
            throw std::runtime_error("failed to load " + path);
        }
    }
    return model;
}

// Renders a turn with a calculator tool the way Model::generate() does.
common_chat_params
apply_template(const std::string& template_name)
{
    const std::string template_source =
      read_file(std::string(LLAMA_MODELS_DIR) + "/templates/" + template_name);
    auto tmpls = common_chat_templates_init(vocabulary(), template_source);

    common_chat_msg user_msg;
    user_msg.role = "user";
    user_msg.content = "Calculate 3 + 4";

    common_chat_tool calculator;
    calculator.name = "calculator";
    calculator.description = "Performs arithmetic";
    calculator.parameters =
      R"({"type":"object","properties":{"a":{"type":"number"},)"
      R"("b":{"type":"number"},"operation":{"type":"string"}},)"
      R"("required":["a","b","operation"]})";

    return agent_cpp::apply_chat_template(
      tmpls.get(), { user_msg }, { calculator });
}

// Feeds a response to the turn's sampler token by token, as
// Model::generate_from_tokens() does with the tokens it samples. llama.cpp
// throws when a token does not fit the grammar, and the sampler never offers
// such a token to a model.
bool
fits_grammar(const common_chat_params& params, const std::string& response)
{
    auto sampler = agent_cpp::init_turn_sampler(
      vocabulary(), agent_cpp::ModelConfig{}, params);

    const llama_vocab* vocab = llama_model_get_vocab(vocabulary());
    try {
        for (llama_token token : common_tokenize(
               vocab, response, false, /* parse_special */ true)) {
            common_sampler_accept(
              sampler.get(), token, /* is_generated */ true);
        }
    } catch (const std::runtime_error&) {
        return false;
    }
    return true;
}

const std::string GRANITE = "ibm-granite-granite-4.0.jinja";

const std::string QWEN35 = "Qwen3.5-4B.jinja";
const std::string QWEN35_CALL = "<tool_call>\n<function=calculator>\n"
                                "<parameter=a>\n3\n</parameter>\n"
                                "<parameter=b>\n4\n</parameter>\n"
                                "<parameter=operation>\nadd\n</parameter>\n"
                                "</function>\n</tool_call>";

// A model's reasoning tags are single tokens of its vocabulary, and so is the
// tool-call tag of many models. The vocabulary used here has none of them, so
// three of its placeholder tokens stand in.
const std::string THINK = "[PAD151667]";
const std::string END_THINK = "[PAD151668]";
const std::string TOOL_CALL = "[PAD151657]";

// What a chat template returns for a turn whose tool call is TOOL_CALL
// followed by a number.
common_chat_params
stand_in_params()
{
    common_chat_params params;
    params.grammar = "root ::= \"" + TOOL_CALL + "\" [0-9]+";
    params.grammar_lazy = true;
    params.grammar_triggers = { { COMMON_GRAMMAR_TRIGGER_TYPE_WORD,
                                  TOOL_CALL } };
    params.preserved_tokens = { TOOL_CALL };
    params.thinking_start_tag = THINK;
    params.thinking_end_tags = { END_THINK };
    return params;
}

}

TEST(test_well_formed_tool_call_fits_grammar)
{
    auto params = apply_template(GRANITE);
    ASSERT_FALSE(params.grammar.empty());

    ASSERT_TRUE(fits_grammar(
      params,
      "<tool_call>\n"
      R"({"name": "calculator", "arguments": {"a": 3, "b": 4, "operation": "add"}})"
      "\n</tool_call>"));
}

// granite-4.0-micro writes its arguments this way when nothing constrains it,
// and the parser then returns the call with empty arguments.
TEST(test_arguments_written_as_string_do_not_fit_grammar)
{
    auto params = apply_template(GRANITE);

    ASSERT_FALSE(fits_grammar(
      params,
      "<tool_call>\n"
      R"({"name": "calculator", "arguments": "{\"a\": 3, \"b\": 4, \"operation\": \"add\"}"})"
      "\n</tool_call>"));
}

TEST(test_call_to_unknown_tool_does_not_fit_grammar)
{
    auto params = apply_template(GRANITE);

    ASSERT_FALSE(fits_grammar(params,
                              "<tool_call>\n"
                              R"({"name": "no_such_tool", "arguments": {}})"
                              "\n</tool_call>"));
}

TEST(test_several_tool_calls_in_one_response_fit_grammar)
{
    auto params = apply_template(QWEN35);

    ASSERT_TRUE(fits_grammar(params, QWEN35_CALL + "\n" + QWEN35_CALL));
}

// This template cannot write several tool calls of one response back into
// the prompt, so its grammar allows one.
TEST(test_one_tool_call_for_template_without_parallel_calls)
{
    auto params = apply_template("meta-llama-Llama-3.1-8B-Instruct.jinja");
    const std::string call =
      R"({"name": "calculator", "parameters": {"a": 3, "b": 4, "operation": "add"}})";

    ASSERT_TRUE(fits_grammar(params, call));
    ASSERT_FALSE(fits_grammar(params, call + ", " + call));
}

// This template's grammar is lazy: it applies from the tool-call tag on, and
// an answer in plain text is free.
TEST(test_plain_answer_is_not_constrained)
{
    auto params = apply_template(GRANITE);
    ASSERT_TRUE(params.grammar_lazy);

    ASSERT_TRUE(fits_grammar(params, "The result of 3 + 4 is 7."));
}

// This template's grammar is not lazy: it holds from the first token, after
// the reasoning block that the generation prompt opens and closes.
TEST(test_grammar_that_applies_from_first_token)
{
    auto params = apply_template(QWEN35);
    ASSERT_FALSE(params.grammar.empty());
    ASSERT_FALSE(params.grammar_lazy);

    ASSERT_TRUE(fits_grammar(params, "The result of 3 + 4 is 7."));
    ASSERT_TRUE(fits_grammar(params, QWEN35_CALL));
    ASSERT_FALSE(fits_grammar(
      params,
      "<tool_call>\n<function=no_such_tool>\n</function>\n</tool_call>"));
}

TEST(test_tool_call_tag_that_is_one_token_triggers_grammar)
{
    auto params = stand_in_params();

    ASSERT_TRUE(fits_grammar(params, "The result is 7."));
    ASSERT_TRUE(fits_grammar(params, TOOL_CALL + "42"));
    ASSERT_FALSE(fits_grammar(params, TOOL_CALL + "forty-two"));
}

// While the model reasons, the tool-call tag is plain text.
TEST(test_tool_call_tag_inside_reasoning_does_not_trigger_grammar)
{
    auto params = stand_in_params();

    ASSERT_TRUE(fits_grammar(params,
                             THINK + "I could write " + TOOL_CALL + "here." +
                               END_THINK + "The result is 7."));
    ASSERT_FALSE(
      fits_grammar(params, THINK + "Done." + END_THINK + TOOL_CALL + "here."));
}

// Some templates open the reasoning block themselves, at the end of the
// prompt.
TEST(test_reasoning_opened_by_generation_prompt)
{
    auto params = stand_in_params();
    params.generation_prompt = "<|im_start|>assistant\n" + THINK;

    ASSERT_TRUE(fits_grammar(params,
                             "I could write " + TOOL_CALL + "here." +
                               END_THINK + "The result is 7."));
    ASSERT_FALSE(
      fits_grammar(params, "Done." + END_THINK + TOOL_CALL + "here."));
}

TEST(test_invalid_grammar_throws_model_error)
{
    common_chat_params params;
    params.grammar = "root ::= (";

    bool thrown = false;
    try {
        agent_cpp::init_turn_sampler(
          vocabulary(), agent_cpp::ModelConfig{}, params);
    } catch (const agent_cpp::ModelError&) {
        thrown = true;
    }
    ASSERT_TRUE(thrown);
}

int
main()
{
    std::cout << "\n=== Running Tool-Call Grammar Unit Tests ===\n"
              << std::endl;

    try {
        RUN_TEST(test_well_formed_tool_call_fits_grammar);
        RUN_TEST(test_arguments_written_as_string_do_not_fit_grammar);
        RUN_TEST(test_call_to_unknown_tool_does_not_fit_grammar);
        RUN_TEST(test_several_tool_calls_in_one_response_fit_grammar);
        RUN_TEST(test_one_tool_call_for_template_without_parallel_calls);
        RUN_TEST(test_plain_answer_is_not_constrained);
        RUN_TEST(test_grammar_that_applies_from_first_token);
        RUN_TEST(test_tool_call_tag_that_is_one_token_triggers_grammar);
        RUN_TEST(test_tool_call_tag_inside_reasoning_does_not_trigger_grammar);
        RUN_TEST(test_reasoning_opened_by_generation_prompt);
        RUN_TEST(test_invalid_grammar_throws_model_error);

        std::cout << "\n=== All tests passed! ✓ ===\n" << std::endl;
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "\n✗ TEST FAILED: " << e.what() << std::endl;
        return 1;
    }
}
