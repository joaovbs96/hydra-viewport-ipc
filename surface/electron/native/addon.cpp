// The add-on for Node and Electron, on Node-API: one build works with every version of both. share.js is its only user.
//
//   open(path)                a channel for one producer; with a socket at `path`, except on macOS
//   withChild(channel, f)     calls f, which starts the producer, and returns what f returns
//   take(channel, pid, gen, count)
//                             the pictures of the pool `gen` that process `pid` has announced, in the order of their slots:
//                             [{ held, ... }], on macOS with width, height, format and ioSurface, else with fd and size
//   takeFence(channel, pid, gen, seq)
//                             the fence of a frame
//   wait(fence, ms, f)        waits for it on another thread, lets go of it and calls f with why that failed, or ''
//   formats(node, f)          asks on another thread what the graphics card can read, and calls f with why that failed, or '',
//                             and with [{ fourcc, modifier }]
//   free(channel, picture or fence)
//                             lets go of it now, not only with the garbage collector
//
// All but free throw when something does not work.
#include "share.h"

namespace {

using namespace hvp::share;

// What an object of JavaScript holds: one of the three, or none after free().
struct Held {
    std::unique_ptr<Channel> channel;
    std::unique_ptr<Picture> picture;
    std::unique_ptr<Fence> fence;
};

napi_value Throw(napi_env env, const std::string& text)
{
    bool pending = false;
    napi_is_exception_pending(env, &pending);
    if (!pending) napi_throw_error(env, nullptr, text.c_str());
    return nullptr;
}

napi_value Wrap(napi_env env, std::unique_ptr<Held> held)
{
    napi_value value = nullptr;
    const auto finalize = [](napi_env, void* data, void*) { delete static_cast<Held*>(data); };
    if (napi_create_external(env, held.get(), finalize, nullptr, &value) != napi_ok) return nullptr;
    held.release();
    return value;
}

template <size_t N>
bool Arguments(napi_env env, napi_callback_info info, napi_value (&args)[N])
{
    size_t count = N;
    return napi_get_cb_info(env, info, &count, args, nullptr, nullptr) == napi_ok && count >= N;
}

Held* Unwrap(napi_env env, napi_value value)
{
    napi_valuetype type;
    void* data = nullptr;
    if (napi_typeof(env, value, &type) != napi_ok || type != napi_external) return nullptr;
    return napi_get_value_external(env, value, &data) == napi_ok ? static_cast<Held*>(data) : nullptr;
}

std::string Text(napi_env env, napi_value value)
{
    size_t size = 0;
    if (napi_get_value_string_utf8(env, value, nullptr, 0, &size) != napi_ok) return {};
    std::string text(size, 0);
    napi_get_value_string_utf8(env, value, text.data(), size + 1, &size);
    return text;
}

// Runs `work` on another thread, then calls `callback` with what `results` gives.
struct Job {
    std::function<void()> work;
    std::function<std::vector<napi_value>(napi_env)> results;
    napi_async_work handle = nullptr;
    napi_ref callback = nullptr;

    static void Start(napi_env env, napi_value callback, std::unique_ptr<Job> job)
    {
        const auto execute = [](napi_env, void* data) { static_cast<Job*>(data)->work(); };
        const auto complete = [](napi_env env, napi_status status, void* data) {
            const std::unique_ptr<Job> job(static_cast<Job*>(data));
            napi_value self, callback, result;
            napi_get_undefined(env, &self);
            napi_get_reference_value(env, job->callback, &callback);
            napi_delete_reference(env, job->callback);
            napi_delete_async_work(env, job->handle);
            if (status != napi_ok) return;  // the program ends
            const std::vector<napi_value> values = job->results(env);
            napi_call_function(env, self, callback, values.size(), values.data(), &result);
        };
        napi_value name;
        if (napi_create_string_utf8(env, "hydra-viewport", NAPI_AUTO_LENGTH, &name) != napi_ok ||
            napi_create_reference(env, callback, 1, &job->callback) != napi_ok ||
            napi_create_async_work(env, nullptr, name, execute, complete, job.get(), &job->handle) != napi_ok ||
            napi_queue_async_work(env, job->handle) != napi_ok) {
            if (job->handle) napi_delete_async_work(env, job->handle);
            if (job->callback) napi_delete_reference(env, job->callback);
            Throw(env, "no other thread");
            return;
        }
        job.release();
    }
};

napi_value String(napi_env env, const std::string& text)
{
    napi_value value = nullptr;
    napi_create_string_utf8(env, text.data(), text.size(), &value);
    return value;
}

napi_value Open(napi_env env, napi_callback_info info)
{
    napi_value args[1];
    std::string error;
    auto held = std::make_unique<Held>();
    held->channel = Channel::Make(Arguments(env, info, args) ? Text(env, args[0]) : "", &error);
    if (!held->channel) return Throw(env, error);
    napi_value value = Wrap(env, std::move(held));
    return value ? value : Throw(env, "no object for the channel");
}

napi_value WithChild(napi_env env, napi_callback_info info)
{
    napi_value args[2], self, result = nullptr;
    napi_valuetype type;
    if (!Arguments(env, info, args) || napi_typeof(env, args[1], &type) != napi_ok || type != napi_function) {
        return Throw(env, "withChild needs a channel and a function");
    }
    Held* held = Unwrap(env, args[0]);
    if (!held || !held->channel) return Throw(env, "the channel is closed");
    napi_get_undefined(env, &self);
    // An exception of the function goes on to the caller, after the channel has put everything back.
    held->channel->WithChild([&] { napi_call_function(env, self, args[1], 0, nullptr, &result); });
    return result;
}

bool AddPicture(napi_env env, napi_value list, uint32_t index, std::unique_ptr<Picture> picture)
{
    const Picture& p = *picture;
    auto held = std::make_unique<Held>();
    held->picture = std::move(picture);
    napi_value external = Wrap(env, std::move(held)), object;
    return external && napi_create_object(env, &object) == napi_ok && p.Describe(env, object) &&
           napi_set_named_property(env, object, "held", external) == napi_ok && napi_set_element(env, list, index, object) == napi_ok;
}

napi_value Take(napi_env env, napi_callback_info info)
{
    napi_value args[4], list;
    int32_t pid = 0;
    uint32_t gen = 0, count = 0;
    if (!Arguments(env, info, args) || napi_get_value_int32(env, args[1], &pid) != napi_ok ||
        napi_get_value_uint32(env, args[2], &gen) != napi_ok || napi_get_value_uint32(env, args[3], &count) != napi_ok) {
        return Throw(env, "take needs a channel and three numbers");
    }
    Held* held = Unwrap(env, args[0]);
    if (!held || !held->channel) return Throw(env, "the channel is closed");
    std::vector<std::unique_ptr<Picture>> pictures;
    std::string error;
    if (!held->channel->Take(pid, gen, count, &pictures, &error)) return Throw(env, error);
    bool ok = napi_create_array(env, &list) == napi_ok;
    for (uint32_t i = 0; ok && i < pictures.size(); ++i) ok = AddPicture(env, list, i, std::move(pictures[i]));
    return ok ? list : Throw(env, "no objects for the pictures");
}

napi_value TakeFence(napi_env env, napi_callback_info info)
{
    napi_value args[4];
    int32_t pid = 0;
    uint32_t gen = 0;
    int64_t seq = 0;
    if (!Arguments(env, info, args) || napi_get_value_int32(env, args[1], &pid) != napi_ok ||
        napi_get_value_uint32(env, args[2], &gen) != napi_ok || napi_get_value_int64(env, args[3], &seq) != napi_ok) {
        return Throw(env, "takeFence needs a channel and three numbers");
    }
    Held* held = Unwrap(env, args[0]);
    if (!held || !held->channel) return Throw(env, "the channel is closed");
    std::string error;
    auto fence = std::make_unique<Held>();
    fence->fence = held->channel->TakeFence(pid, gen, uint64_t(seq), &error);
    if (!fence->fence) return Throw(env, error);
    napi_value value = Wrap(env, std::move(fence));
    return value ? value : Throw(env, "no object for the fence");
}

napi_value Wait(napi_env env, napi_callback_info info)
{
    struct State { std::unique_ptr<Fence> fence; std::string error; };
    napi_value args[3];
    uint32_t limit = 0;
    if (!Arguments(env, info, args) || napi_get_value_uint32(env, args[1], &limit) != napi_ok) return Throw(env, "wait needs a fence and a limit");
    Held* held = Unwrap(env, args[0]);
    if (!held || !held->fence) return Throw(env, "the fence is gone");
    const auto state = std::make_shared<State>();
    state->fence = std::move(held->fence);
    auto job = std::make_unique<Job>();
    job->work = [state, limit] { state->error = state->fence->Wait(limit); state->fence.reset(); };
    job->results = [state](napi_env env) { return std::vector{String(env, state->error)}; };
    Job::Start(env, args[2], std::move(job));
    return nullptr;
}

napi_value Formats(napi_env env, napi_callback_info info)
{
    struct State { std::string node, error; std::vector<ImportFormat> formats; };
    napi_value args[2];
    if (!Arguments(env, info, args)) return Throw(env, "formats needs a render node and a function");
    const auto state = std::make_shared<State>();
    state->node = Text(env, args[0]);
    auto job = std::make_unique<Job>();
    job->work = [state] { state->formats = ImportFormats(state->node, &state->error); };
    job->results = [state](napi_env env) {
        napi_value list;
        napi_create_array(env, &list);
        for (uint32_t i = 0; i < state->formats.size(); ++i) {
            napi_value format, fourcc, modifier;
            napi_create_object(env, &format);
            napi_create_uint32(env, state->formats[i].fourcc, &fourcc);
            napi_create_bigint_uint64(env, state->formats[i].modifier, &modifier);
            napi_set_named_property(env, format, "fourcc", fourcc);
            napi_set_named_property(env, format, "modifier", modifier);
            napi_set_element(env, list, i, format);
        }
        return std::vector{String(env, state->error), list};
    };
    Job::Start(env, args[1], std::move(job));
    return nullptr;
}

napi_value Free(napi_env env, napi_callback_info info)
{
    napi_value args[1];
    if (!Arguments(env, info, args)) return nullptr;
    if (Held* held = Unwrap(env, args[0])) *held = {};
    return nullptr;
}

}  // namespace

NAPI_MODULE_INIT()
{
    const napi_property_descriptor functions[] = {
        {"open", nullptr, Open, nullptr, nullptr, nullptr, napi_enumerable, nullptr},
        {"withChild", nullptr, WithChild, nullptr, nullptr, nullptr, napi_enumerable, nullptr},
        {"take", nullptr, Take, nullptr, nullptr, nullptr, napi_enumerable, nullptr},
        {"takeFence", nullptr, TakeFence, nullptr, nullptr, nullptr, napi_enumerable, nullptr},
        {"wait", nullptr, Wait, nullptr, nullptr, nullptr, napi_enumerable, nullptr},
        {"formats", nullptr, Formats, nullptr, nullptr, nullptr, napi_enumerable, nullptr},
        {"free", nullptr, Free, nullptr, nullptr, nullptr, napi_enumerable, nullptr},
    };
    if (napi_define_properties(env, exports, std::size(functions), functions) != napi_ok) return Throw(env, "no functions");
    return exports;
}
