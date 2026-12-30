# agent.cpp

Building blocks for **local** agents in C++.

> [!NOTE]
> This library is designed for running small language models locally using [llama.cpp](https://github.com/ggml-org/llama.cpp). If you want to call external LLM APIs, this is not the right fit.

# Examples

- **[Context Engineering](./examples/context-engineering/README.md)** - Use callbacks to manipulate the context between iterations of the agent loop.

- **[Grammar](./examples/grammar/README.md)** - Constrain model output to a GBNF grammar so every response matches a fixed structure.

- **[LoRA](./examples/lora/README.md)** - Apply a GGUF LoRA adapter to a model with a configurable scale.

- **[Memory](./examples/memory/README.md)** - Use tools that allow an agent to store and retrieve relevant information across conversations.

- **[Multi-Agent](./examples/multi-agent/README.md)** - Build a multi-agent system with weight sharing where a main agent delegates to specialized sub-agents.

- **[Shell](./examples/shell/README.md)** - Allow an agent to write shell scripts to perform multiple actions at once. Demonstrates human-in-the-loop interactions via callbacks.

- **[Tracing](./examples/tracing/README.md)** - Use callbacks to collect a record of the steps of the agent loop with OpenTelemetry.

You need to download a GGUF model in order to run the examples, the default model configuration is set for `granite-4.0-micro`:

```bash
wget https://huggingface.co/ibm-granite/granite-4.0-micro-GGUF/resolve/main/granite-4.0-micro-Q8_0.gguf
```

> [!IMPORTANT]
> The examples use default `ModelConfig` values optimized for `granite-4.0-micro`. If you use a different model, you should adapt these values (context size, temperature, sampling parameters, etc.) to your specific use case.

# Building Blocks

We define an `agent` with the following building blocks:

- [Agent Loop](./#agent-loop)
- [Callbacks](./#callbacks)
- [Instructions](./#instructions)
- [Model](./#model)
- [Tools](./#tools)

## Agent Loop

In the current LLM (Large Language Models) world, and `agent` is usually a simple loop that intersperses `Model Calls` and `Tool Executions`, until a stop condition is met.

> [!IMPORTANT]
> There are different ways to implement stop conditions.
> By default, we let the agent decide when to end the loop, by generating an output *without* tool executions.
> You can implement additional stop conditions via callbacks.

### Supplying a generation function

If your application already runs a local model in another process, use
`Agent::with_generator` to reuse it. The agent still runs the tools, appends
their results to the conversation and invokes lifecycle callbacks.

```cpp
auto agent = agent_cpp::Agent::with_generator(
    [&client](const std::vector<common_chat_msg>& messages,
              const std::vector<common_chat_tool>& tools,
              const agent_cpp::ResponseCallback& on_chunk) {
        return client.generate(messages, tools, on_chunk);
    },
    std::move(tools));
```

Here `client` belongs to the application and must outlive the agent. Each call
returns one complete assistant `common_chat_msg`, including any tool calls.
For streaming, forward chunks to `on_chunk` when it is set. The application
handles transport and parsing. The library still links against llama.cpp.

With this factory, `get_model()` returns `nullptr` and `load_or_create_cache()`
returns `false`. See the [scripted tool round trip](tests/test_generator.cpp)
for an example that needs no model weights.

## Callbacks

Callbacks allow you to hook into the agent lifecycle at specific points:

- `before_agent_loop` / `after_agent_loop` - Run logic at the start/end of the agent loop
- `before_llm_call` / `after_llm_call` - Intercept or modify messages before/after model inference
- `before_tool_execution` / `after_tool_execution` - Validate, skip, or handle tool calls and their results

Use callbacks for logging, context manipulation, human-in-the-loop approval, or error recovery.

## Instructions

A system prompt that defines the agent's behavior and capabilities. Passed to the `Agent` constructor and automatically prepended to conversations.

## Model

Encapsulates **local** LLM initialization and inference using [llama.cpp](https://github.com/ggml-org/llama.cpp). This is tightly coupled to llama.cpp and requires models in GGUF format.

Handles:

- Loading GGUF model files (quantized models recommended for efficiency)
- Chat template application and tokenization
- Text generation with configurable sampling (temperature, top_p, top_k, etc.)
- KV cache management for efficient prompt caching

### Grammar-constrained output

Model output can be constrained to a [GBNF grammar](https://github.com/ggml-org/llama.cpp/blob/master/grammars/README.md) to enforce structured formats (e.g. JSON, yes/no answers):

```cpp
ModelConfig config;
config.grammar = agent_cpp::load_grammar_file("path/to/grammar.gbnf");
config.grammar_root = "root"; // optional, defaults to "root"
```

A grammar constrains every response, including the ones the agent would use to call a tool. If the grammar does not allow the tool-call format, the agent cannot call tools, so grammars are best used with agents that only need to produce text.

See the [Grammar example](./examples/grammar/README.md) for a full working demo.

### LoRA adapters

Each `Model` can load its own [LoRA adapters](https://github.com/ggml-org/llama.cpp/tree/master/tools/completion#lora-low-rank-adaptation-adapters) on top of the shared base weights, useful for giving specialized agents in a [multi-agent](./examples/multi-agent/README.md) setup their own fine-tuned behavior without duplicating the base model in memory:

```cpp
ModelConfig config;
config.loras = {
    { "path/to/adapter.gguf", 1.0F },  // path, scale (defaults to 1.0)
};

auto model = Model::create_with_weights(shared_weights, config);
```

Multiple adapters may be stacked by adding more entries; each is scaled independently. See the [LoRA example](./examples/lora/README.md) for instructions on converting adapters from common training formats to GGUF.

> [!NOTE]
> Prompt cache files do not record which adapters were active when they were created. If you use `load_or_create_cache`, use a separate cache file for each adapter setup (paths and scales), or delete the cache after changing adapters; otherwise the stale cache is silently reused.

### Reasoning

Some models can reason ("think") before they answer, when their chat template is asked to turn that on:

```cpp
ModelConfig config;
config.enable_thinking = true; // defaults to false
```

The reasoning is not part of the answer. `generate()` returns it in the message's `reasoning_content` and the answer in `content`, and the agent loop keeps both in the conversation. The response callback streams the raw model output, which includes the reasoning and its tags.

## Tools

Tools extend the agent's capabilities beyond text generation. Each tool defines:

- **Name and description** - Helps the model understand when to use it
- **Parameters schema** - JSON Schema defining expected arguments
- **Execute function** - The actual implementation

When the model decides to use a tool, the agent parses the tool call, executes it, and feeds the result back into the conversation.

With tools, the model's responses follow the grammar that llama.cpp derives from the chat template and the tools' schemas, as in `llama-server`: a tool call has to name one of the tools and to be written in the format the template's parser reads, and a response can hold several calls if the template supports that. Most templates apply the grammar from the tool-call tag on, so answers in plain text stay free. How closely the arguments are held to the schema depends on the template, and some templates provide no grammar. A grammar set in `ModelConfig::grammar` (see [Grammar-constrained output](#grammar-constrained-output)) replaces the template's.

# Usage

**C++ Standard:** Requires **C++17** or higher.

## Option 1: FetchContent (Recommended)

The easiest way to integrate agent.cpp into your CMake project:

```cmake
include(FetchContent)
FetchContent_Declare(
    agent-cpp
    GIT_REPOSITORY https://github.com/mozilla-ai/agent.cpp
    GIT_TAG main  # or a specific release tag like v0.1.0
)
FetchContent_MakeAvailable(agent-cpp)

add_executable(my_app main.cpp)
target_link_libraries(my_app PRIVATE agent-cpp::agent)
```

## Option 2: Installed Package

Build and install agent.cpp, then use `find_package`:

```bash
# Clone and build
git clone --recursive https://github.com/mozilla-ai/agent.cpp
cd agent.cpp
cmake -B build -DAGENT_CPP_INSTALL=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build

# Install (use --prefix for custom location)
cmake --install build --prefix ~/.local/agent-cpp
```

Then in your project:

```cmake
# If installed to a custom prefix, tell CMake where to find it
list(APPEND CMAKE_PREFIX_PATH "~/.local/agent-cpp")

find_package(agent-cpp REQUIRED)

add_executable(my_app main.cpp)
target_link_libraries(my_app PRIVATE agent-cpp::agent)
```

## Option 3: Git Submodule

Add agent.cpp as a submodule and include it directly:

```bash
git submodule add https://github.com/mozilla-ai/agent.cpp agent.cpp
git submodule update --init --recursive
```

```cmake
add_subdirectory(agent.cpp)
target_link_libraries(my_app PRIVATE agent-cpp::agent)
```

### Hardware Acceleration

This project uses [llama.cpp](https://github.com/ggml-org/llama.cpp) as a submodule. You can enable hardware-specific acceleration by passing the appropriate CMake flags when building. For example:

```bash
# CUDA (NVIDIA GPUs)
cmake -B build -DGGML_CUDA=ON

# OpenBLAS (CPU)
cmake -B build -DGGML_BLAS=ON -DGGML_BLAS_VENDOR=OpenBLAS
```

For a complete list of build options and backend-specific instructions, see the [llama.cpp build documentation](https://github.com/ggml-org/llama.cpp/blob/master/docs/build.md).
