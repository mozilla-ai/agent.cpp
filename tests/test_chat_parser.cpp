#include "model.h"
#include "test_utils.h"
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>

#ifndef LLAMA_TEMPLATES_DIR
#error "LLAMA_TEMPLATES_DIR must be defined"
#endif

namespace {

// Progress markers on stderr, unbuffered: if a test hangs (as this one did on
// Windows) the ctest timeout output shows exactly which phase it stalled in.
void
trace(const std::string& phase)
{
    std::cerr << "[trace] " << phase << std::endl;
}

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

// Renders a turn the way Model::generate() does, so the parser under test is
// fed the common_chat_params the real code path produces. The special tokens
// stand in for those of a model's vocabulary.
common_chat_params
apply_template(const std::string& template_name,
               bool with_tools,
               const common_peg_tokens& specials = {},
               bool enable_thinking = false)
{
    const std::string template_path =
      std::string(LLAMA_TEMPLATES_DIR) + "/" + template_name;

    trace("reading " + template_path);
    const std::string template_source = read_file(template_path);

    trace("initializing templates");
    auto tmpls = common_chat_templates_init(nullptr, template_source);
    common_chat_templates_set_specials(tmpls.get(), specials);

    common_chat_msg user_msg;
    user_msg.role = "user";
    user_msg.content = "Calculate 3 + 4";

    std::vector<common_chat_tool> tools;
    if (with_tools) {
        common_chat_tool calculator;
        calculator.name = "calculator";
        calculator.description = "Performs arithmetic";
        calculator.parameters =
          R"({"type":"object","properties":{"a":{"type":"number"},)"
          R"("b":{"type":"number"},"operation":{"type":"string"}},)"
          R"("required":["a","b","operation"]})";
        tools = { calculator };
    }
    agent_cpp::ModelConfig config;
    config.enable_thinking = enable_thinking;

    trace("applying template");
    auto params =
      agent_cpp::apply_chat_template(tmpls.get(), { user_msg }, tools, config);
    trace("template applied");

    return params;
}

}

// Regression test for tool calls being returned as raw text instead of being
// parsed. llama.cpp ggml-org/llama.cpp#18675 moved parsing to a PEG parser
// derived from the chat template; parse_response() must forward both the
// derived parser and the generation prompt it was built against, otherwise
// common_chat_parse() falls back to a pure-content parser.
TEST(test_tool_call_is_parsed_from_response)
{
    auto params = apply_template("ibm-granite-granite-4.0.jinja", true);
    ASSERT_TRUE(!params.parser.empty());

    const std::string response =
      "<tool_call>\n"
      R"({"name": "calculator", "arguments": {"a": 3, "b": 4, "operation": "add"}})"
      "\n</tool_call>";

    auto parsed = agent_cpp::parse_response(params, response);

    ASSERT_EQ(parsed.role, std::string("assistant"));
    ASSERT_EQ(parsed.tool_calls.size(), static_cast<size_t>(1));
    ASSERT_EQ(parsed.tool_calls[0].name, std::string("calculator"));
    ASSERT_TRUE(parsed.tool_calls[0].arguments.find("\"operation\"") !=
                std::string::npos);
    ASSERT_TRUE(parsed.content.empty());
    // This format carries no id for the call, so it is given one
    ASSERT_EQ(parsed.tool_calls[0].id.size(), static_cast<size_t>(9));
}

// A plain answer must still come back as content, with no spurious tool calls.
TEST(test_every_tool_call_of_a_response_is_parsed)
{
    auto params = apply_template("Qwen3.5-4B.jinja", true);

    const std::string response =
      "<tool_call>\n<function=calculator>\n"
      "<parameter=a>\n3\n</parameter>\n<parameter=b>\n4\n</parameter>\n"
      "<parameter=operation>\nadd\n</parameter>\n</function>\n</tool_call>\n"
      "<tool_call>\n<function=calculator>\n"
      "<parameter=a>\n5\n</parameter>\n<parameter=b>\n6\n</parameter>\n"
      "<parameter=operation>\nmultiply\n</parameter>\n</function>\n"
      "</tool_call>";

    auto parsed = agent_cpp::parse_response(params, response);

    ASSERT_EQ(parsed.tool_calls.size(), static_cast<size_t>(2));
    ASSERT_TRUE(parsed.tool_calls[0].arguments.find("add") !=
                std::string::npos);
    ASSERT_TRUE(parsed.tool_calls[1].arguments.find("multiply") !=
                std::string::npos);
    ASSERT_TRUE(parsed.tool_calls[0].id != parsed.tool_calls[1].id);
}

TEST(test_plain_response_is_parsed_as_content)
{
    auto params = apply_template("ibm-granite-granite-4.0.jinja", true);

    auto parsed =
      agent_cpp::parse_response(params, "The result of 3 + 4 is 7.");

    ASSERT_TRUE(parsed.tool_calls.empty());
    ASSERT_EQ(parsed.content, std::string("The result of 3 + 4 is 7."));
}

// Templates rendered without tools still parse ordinary content.
TEST(test_response_without_tools_is_parsed_as_content)
{
    auto params = apply_template("ibm-granite-granite-4.0.jinja", false);

    auto parsed = agent_cpp::parse_response(params, "Hello!");

    ASSERT_TRUE(parsed.tool_calls.empty());
    ASSERT_EQ(parsed.content, std::string("Hello!"));
}

// Models usually spell their tool-call markers as single special tokens. A
// parser built for such a template matches a marker only where the response
// carries that token's id (ggml-org/llama.cpp#29307), so the ids must reach
// it with the text.
TEST(test_special_token_tool_call_is_parsed_with_token_ids)
{
    const llama_token text_id = 0;
    const llama_token open_id = 1;
    const llama_token close_id = 2;
    common_peg_tokens specials;
    specials.ids = { { "<tool_call>", open_id }, { "</tool_call>", close_id } };
    for (const auto& [text, id] : specials.ids) {
        specials.tokens.emplace(
          id, common_peg_token{ text, LLAMA_TOKEN_ATTR_CONTROL });
    }

    auto params = apply_template("Qwen3-Coder.jinja", true, specials);

    // As Model::generate_from_tokens() collects them: each piece with the id
    // of the token it came from
    common_chat_input response;
    response.append("<tool_call>", open_id);
    response.append("\n<function=calculator>\n"
                    "<parameter=a>\n3\n</parameter>\n"
                    "<parameter=b>\n4\n</parameter>\n"
                    "<parameter=operation>\nadd\n</parameter>\n"
                    "</function>\n",
                    text_id);
    response.append("</tool_call>", close_id);

    auto parsed =
      agent_cpp::parse_response(params, response, /* vocab */ nullptr);

    ASSERT_EQ(parsed.role, std::string("assistant"));
    ASSERT_EQ(parsed.tool_calls.size(), static_cast<size_t>(1));
    ASSERT_EQ(parsed.tool_calls[0].name, std::string("calculator"));
    ASSERT_TRUE(parsed.tool_calls[0].arguments.find("\"operation\"") !=
                std::string::npos);
    ASSERT_TRUE(parsed.content.empty());

    // The same text without its token ids does not spell the special tokens
    auto plain = agent_cpp::parse_response(params, response.text);

    ASSERT_TRUE(plain.tool_calls.empty());
}

// With thinking off this template closes an empty reasoning block in the
// generation prompt. That block is not part of the answer.
TEST(test_thinking_off_leaves_no_reasoning_markup_in_content)
{
    auto params = apply_template("Qwen3.5-4B.jinja", false);
    ASSERT_TRUE(params.generation_prompt.find("</think>") != std::string::npos);

    auto parsed = agent_cpp::parse_response(params, "The result is 7.");

    ASSERT_EQ(parsed.content, std::string("The result is 7."));
    ASSERT_TRUE(parsed.reasoning_content.empty());
}

// ModelConfig::enable_thinking reaches the template: the generation prompt
// then leaves the reasoning block open for the model to fill.
TEST(test_reasoning_is_returned_apart_from_content)
{
    auto params = apply_template("Qwen3.5-4B.jinja", false, {}, true);
    ASSERT_TRUE(params.generation_prompt.find("<think>") != std::string::npos);
    ASSERT_TRUE(params.generation_prompt.find("</think>") == std::string::npos);

    auto parsed = agent_cpp::parse_response(
      params, "I add the two numbers.\n</think>\n\nThe result is 7.");

    ASSERT_EQ(parsed.content, std::string("The result is 7."));
    ASSERT_EQ(parsed.reasoning_content, std::string("I add the two numbers."));
}

// Reasoning ahead of a tool call is kept, and the call is still parsed.
TEST(test_reasoning_before_tool_call)
{
    auto params = apply_template("Qwen-Qwen3-0.6B.jinja", true, {}, true);

    const std::string response =
      "<think>\nI should use the calculator.\n</think>\n\n"
      "<tool_call>\n"
      R"({"name": "calculator", "arguments": {"a": 3, "b": 4, "operation": "add"}})"
      "\n</tool_call>";

    auto parsed = agent_cpp::parse_response(params, response);

    ASSERT_EQ(parsed.tool_calls.size(), static_cast<size_t>(1));
    ASSERT_EQ(parsed.tool_calls[0].name, std::string("calculator"));
    ASSERT_TRUE(parsed.content.empty());
    ASSERT_TRUE(parsed.reasoning_content.find("I should use the calculator.") !=
                std::string::npos);
}

// The messages alone, as Agent renders them for the prompt cache, carry no
// generation prompt.
TEST(test_template_without_generation_prompt)
{
    const std::string template_source = read_file(
      std::string(LLAMA_TEMPLATES_DIR) + "/ibm-granite-granite-4.0.jinja");
    auto tmpls = common_chat_templates_init(nullptr, template_source);

    common_chat_msg system_msg;
    system_msg.role = "system";
    system_msg.content = "You are a calculator.";

    auto turn = agent_cpp::apply_chat_template(tmpls.get(), { system_msg }, {});
    auto prefix =
      agent_cpp::apply_chat_template(tmpls.get(),
                                     { system_msg },
                                     {},
                                     agent_cpp::ModelConfig{},
                                     /* add_generation_prompt */ false);

    ASSERT_FALSE(turn.generation_prompt.empty());
    ASSERT_EQ(prefix.prompt.str() + turn.generation_prompt, turn.prompt.str());
}

int
main()
{
    std::cout << "\n=== Running Chat Parser Unit Tests ===\n" << std::endl;

    try {
        RUN_TEST(test_tool_call_is_parsed_from_response);
        RUN_TEST(test_every_tool_call_of_a_response_is_parsed);
        RUN_TEST(test_plain_response_is_parsed_as_content);
        RUN_TEST(test_response_without_tools_is_parsed_as_content);
        RUN_TEST(test_special_token_tool_call_is_parsed_with_token_ids);
        RUN_TEST(test_thinking_off_leaves_no_reasoning_markup_in_content);
        RUN_TEST(test_reasoning_is_returned_apart_from_content);
        RUN_TEST(test_reasoning_before_tool_call);
        RUN_TEST(test_template_without_generation_prompt);

        std::cout << "\n=== All tests passed! ✓ ===\n" << std::endl;
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "\n✗ TEST FAILED: " << e.what() << std::endl;
        return 1;
    }
}
