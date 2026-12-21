#include "agent.h"
#include "test_utils.h"

using namespace agent_cpp;

namespace {

class Echo : public Tool
{
  public:
    std::string get_name() const override { return "echo"; }
    common_chat_tool get_definition() const override
    {
        return { get_name(), "Echo a word", R"({"type":"object"})" };
    }
    std::string execute(const json& args) override { return args.at("word"); }
};

class Trace : public Callback
{
  public:
    std::string events;
    void before_llm_call(std::vector<common_chat_msg>&) override
    {
        events += "before ";
    }
    void after_llm_call(common_chat_msg&) override { events += "after "; }
};

TEST(generator_round_trip)
{
    std::vector<std::unique_ptr<Tool>> tools;
    tools.push_back(std::make_unique<Echo>());
    std::vector<std::unique_ptr<Callback>> callbacks;
    auto trace = std::make_unique<Trace>();
    auto& events = trace->events;
    callbacks.push_back(std::move(trace));

    auto generate = [&](const std::vector<common_chat_msg>& history,
                        const std::vector<common_chat_tool>& definitions,
                        const ResponseCallback& stream) {
        events += "generate ";
        ASSERT_EQ(definitions.size(), 1u);
        ASSERT_EQ(definitions.front().name, "echo");
        common_chat_msg reply;
        reply.role = "assistant";
        if (history.size() == 2) {
            ASSERT_EQ(history.front().content, "Use echo");
            ASSERT_EQ(history.back().content, "Hello");
            reply.tool_calls.push_back(
              { "echo", R"({"word":"Hello"})", "call-1" });
        } else {
            ASSERT_EQ(history.size(), 4u);
            ASSERT_EQ(history.back().role, "tool");
            ASSERT_EQ(history.back().tool_call_id, "call-1");
            ASSERT_EQ(history.back().content, "Hello");
            stream("Hello");
            stream("!");
            reply.content = "Hello!";
        }
        return reply;
    };
    auto agent = Agent::with_generator(
      generate, std::move(tools), std::move(callbacks), "Use echo");
    ASSERT_TRUE(agent.get_model() == nullptr);
    ASSERT_FALSE(agent.load_or_create_cache("unused"));
    std::vector<common_chat_msg> messages(1);
    messages.front().role = "user";
    messages.front().content = "Hello";
    std::string streamed;
    auto answer = agent.run_loop(
      messages, [&](const std::string& chunk) { streamed += chunk; });
    ASSERT_EQ(answer, "Hello!");
    ASSERT_EQ(streamed, answer);
    ASSERT_EQ(messages.size(), 5u);
    ASSERT_EQ(messages.back().content, answer);
    ASSERT_EQ(events, "before generate after before generate after ");
}

TEST(generator_error)
{
    auto agent = Agent::with_generator(
      [](const auto&,
         const auto&,
         const ResponseCallback& stream) -> common_chat_msg {
          ASSERT_FALSE(stream);
          throw ModelError("generation failed");
      },
      {});
    std::vector<common_chat_msg> messages(1);
    messages.front().role = "user";
    try {
        agent.run_loop(messages);
        ASSERT_FAIL("Expected ModelError");
    } catch (const ModelError& error) {
        ASSERT_STREQ(error.what(), "Model error: generation failed");
    }
    ASSERT_EQ(messages.size(), 1u);
}

TEST(generator_tool_call_without_id)
{
    std::vector<std::unique_ptr<Tool>> tools;
    tools.push_back(std::make_unique<Echo>());

    auto generate = [](const std::vector<common_chat_msg>& history,
                       const std::vector<common_chat_tool>&,
                       const ResponseCallback&) {
        common_chat_msg reply;
        reply.role = "assistant";
        if (history.back().role == "user") {
            reply.tool_calls.push_back({ "echo", R"({"word":"Hi"})", "" });
        } else {
            reply.content = "done";
        }
        return reply;
    };
    auto agent = Agent::with_generator(generate, std::move(tools));
    std::vector<common_chat_msg> messages(1);
    messages.front().role = "user";
    messages.front().content = "Hi";
    agent.run_loop(messages);

    ASSERT_EQ(messages.size(), 4u);
    const auto& call_id = messages[1].tool_calls.at(0).id;
    ASSERT_EQ(call_id.size(), 9u);
    ASSERT_EQ(messages[2].role, "tool");
    ASSERT_EQ(messages[2].tool_call_id, call_id);
}

TEST(empty_generator)
{
    try {
        Agent::with_generator({}, {});
        ASSERT_FAIL("Expected ModelError");
    } catch (const ModelError&) {
    }
}

} // namespace

int
main()
{
    RUN_TEST(generator_round_trip);
    RUN_TEST(generator_error);
    RUN_TEST(generator_tool_call_without_id);
    RUN_TEST(empty_generator);
}
