#include "patchbay.impl.hpp"
#include "logger.hpp"

#include <cerrno>
#include <cstring>
#include <string_view>

#include <pipewire/node.h>
#include <pipewire/context.h>

#include <rohrkabel/device/device.hpp>
#include <rohrkabel/spa/pod/builder.hpp>

#include <rohrkabel/registry/events.hpp>
#include <rohrkabel/registry/registry.hpp>

#include <glaze/glaze.hpp>

namespace vencord
{
    using enum logger::level;
    using namespace std::chrono_literals;

    patchbay::impl::impl()
    {
        auto [pw_sender, pw_receiver] = pw::channel<pw_recipe>();
        auto [cr_sender, cr_receiver] = cr::channel<cr_recipe>();

        sender   = std::make_unique<pw_recipe::sender>(std::move(pw_sender));
        receiver = std::make_unique<cr_recipe::receiver>(std::move(cr_receiver));
        worker   = std::jthread{std::bind_front(&impl::start, this), std::move(pw_receiver), std::move(cr_sender)};

        if (!receiver->recv_as<ready>()->success)
        {
            throw std::runtime_error{"failed to create patchbay instance"};
        }

        logger::get()(debug, "[patchbay] (init) pw_receiver is ready");
    }

    patchbay::impl::~impl()
    {
        sender->send(quit{});
        receiver->try_recv_as<quit>(500ms);
    }

    void patchbay::impl::cleanup(clean kind)
    {
        virt_links.clear();
        workaround_target.reset();

        if (kind != clean::with_mic)
        {
            return;
        }

        options.reset();
        virt_mic.reset();
    }

    coco::task<std::optional<patchbay::impl::map<pw::port_info>>> patchbay::impl::await_ports(pw::node_info info)
    {
        using clock = std::chrono::steady_clock;
        auto rtn    = map<pw::port_info>{};

        for (const auto start = clock::now(); (rtn = ports_of(info)).size() < 4 && clock::now() - start < 5s;)
        {
            co_await core->sync();
        }

        if (rtn.size() < 4)
        {
            co_return std::nullopt;
        }

        co_return rtn;
    }

    coco::task<void> patchbay::impl::create_mic(bool should_mute)
    {
        auto receiver = co_await core->create(pw::null_factory{
            .type      = pw::null_factory::kind::sink,
            .name      = "vencord-sink",
            .positions = {"FL", "FR"},
        });

        if (!receiver.has_value())
        {
            co_return logger::get()(error, "[patchbay] (create_mic) failed to create receiver: {}",
                                    receiver.error().message);
        }

        const auto receiver_info  = receiver->info();
        const auto receiver_ports = co_await await_ports(receiver_info);

        if (!receiver_ports.has_value())
        {
            co_return logger::get()(error, "[patchbay] (create_mic) failed to wait for ports of receiver");
        }

        if (should_mute)
        {
            co_await mute(receiver_info, true);
        }

        auto source = co_await core->create(pw::null_factory{
            .type      = pw::null_factory::kind::source,
            .name      = "vencord-screen-share",
            .positions = {"FL", "FR"},
        });

        if (!source.has_value())
        {
            co_return logger::get()(error, "[patchbay] (create_mic) failed to create source: {}", source.error().message);
        }

        const auto source_info  = source->info();
        const auto source_ports = co_await await_ports(source_info);

        if (!source_ports.has_value())
        {
            co_return logger::get()(error, "[patchbay] (create_mic) failed to wait for ports of source");
        }

        static const auto is_output = [](const auto &info)
        {
            return info.direction == pw::port_direction::output;
        };
        static const auto is_input = [](const auto &info)
        {
            return info.direction == pw::port_direction::input;
        };
        static const auto matching_port = [](auto from, auto to)
        {
            return from.props["audio.channel"] == to.props["audio.channel"];
        };

        const auto candidates = *source_ports                  //
                                | std::views::values           //
                                | std::views::filter(is_input) //
                                | std::ranges::to<std::vector>();

        const auto sources = *receiver_ports                 //
                             | std::views::values            //
                             | std::views::filter(is_output) //
                             | std::ranges::to<std::vector>();

        auto links = std::vector<pw::link>{};

        for (const auto &port : sources)
        {
            const auto match = std::ranges::find_if(candidates, std::bind_front(matching_port, port));

            if (match == candidates.end())
            {
                logger::get()(error, "[patchbay] (create_mic) could not find matching port: {}", port.id);
                co_return;
            }

            auto link = co_await core->create(pw::link_factory{
                .input  = match->id,
                .output = port.id,
            });

            if (!link.has_value())
            {
                logger::get()(error, "[patchbay] (create_mic) could not create link ({} -> {}): {}", port.id, match->id,
                              link.error().message);
                co_return;
            }

            links.emplace_back(std::move(*link));
        }

        virt_mic = share_node{
            .loopback_receiver = std::move(*receiver),
            .chromium_source   = std::move(*source),
            .links             = std::move(links),
        };

        logger::get()("[patchbay] (create_mic) created sharing setup");
        logger::get()("[patchbay] (create_mic) ├ receiver: {}", virt_mic->loopback_receiver.id());
        logger::get()("[patchbay] (create_mic) └ source: {}", virt_mic->chromium_source.id());
    }

    coco::task<void> patchbay::impl::mute(pw::node_info info, bool value)
    {
        auto node = co_await registry->bind<pw::node>(info.id);

        if (!node.has_value())
        {
            co_return logger::get()(error, "[patchbay] (mute) failed to bind {}: {}", info.id, node.error().message);
        }

        auto builder = pw::spa::pod_builder::create();
        {
            builder.push_object(pw::spa::type::object_props, pw::spa::param::props);
            builder.prop(pw::spa::prop::mute);
            builder.write(value);
            builder.prop(pw::spa::prop::monitor_mute);
            builder.write(value);
        }
        auto pod = builder.pop();

        if (!pod.has_value())
        {
            co_return logger::get()(error, "[patchbay] (mute) failed to build pod");
        }

        node->set_param(pw::spa::param::props, 0, *pod);
        co_await core->sync();

        logger::get()(debug, "[patchbay] (mute) {} {}", value ? "muted" : "unmuted", info.id);
    }

    static bool matches(const std::vector<node> &targets, pw::spa::dict props) // NOLINT(*-anonymous-namespace)
    {
        const auto props_match = [&](const auto &prop)
        {
            return props[prop.first] == prop.second;
        };

        const auto has_target = [&](const auto &target)
        {
            return std::ranges::all_of(target, props_match);
        };

        return std::ranges::any_of(targets, has_target);
    }

    coco::task<void> patchbay::impl::redirect(std::optional<pw::node_info> info)
    {
        if (!options.has_value())
        {
            co_return;
        }

        if (!meta.has_value())
        {
            logger::get()(debug, "[patchbay] (redirect) metadata not available");
            co_return;
        }

        if (!virt_mic.has_value())
        {
            logger::get()(debug, "[patchbay] (redirect) virt-mic not available");
            co_return;
        }

        const auto pred = [this](const auto &item)
        {
            return matches(options->workaround, item.props);
        };

        if (!info.has_value())
        {
            const auto node = std::ranges::find_if(nodes, pred, [](auto &&item) { return item.second; });
            info            = (node == nodes.end() ? std::nullopt : std::optional<pw::node_info>{node->second});
        }
        else if (!pred(*info))
        {
            logger::get()(debug, "[patchbay] (redirect) {} did not match workaround criteria", info->id);
            co_return;
        }

        if (!info.has_value())
        {
            logger::get()(debug, "[patchbay] (redirect) could not find node matching redirect criteria");
            co_return;
        }

        static const auto make = []<typename T>(auto id, T &&fn)
        {
            return std::shared_ptr<std::uint32_t>{new std::uint32_t{id}, [fn = std::forward<T>(fn)](auto *item)
                                                  {
                                                      fn(*item);
                                                      delete item;
                                                  }};
        };

        const auto serial  = virt_mic->chromium_source.info().props.at("object.serial");
        const auto cleanup = [this](auto id)
        {
            if (!meta.has_value())
            {
                return;
            }

            meta->value.clear_property(id, "node.target");
            meta->value.clear_property(id, "target.object");
        };

        workaround_target.reset();
        {
            meta->value.set_property(info->id, "node.target", "Spa:Id", std::format("{}", virt_mic->chromium_source.id()));
            meta->value.set_property(info->id, "target.object", "Spa:Id", serial);
        }
        workaround_target = make(info->id, cleanup);

        logger::get()(debug, "[patchbay] (redirect) redirected {}", info->id);
    }

    bool patchbay::impl::should_link(const pw::node_info &node)
    {
        static const auto accept = []()
        {
            logger::get()(debug, "[patchbay] (should_link) └ accepted!");
            return true;
        };

        static const auto reject = [](std::string_view reason)
        {
            logger::get()(debug, "[patchbay] (should_link) └ {}", reason);
            return false;
        };

        if (!options.has_value())
        {
            return false;
        }

        auto props = node.props;
        logger::get()(debug, "[patchbay] (should_link) checking {}", node.id);

        if (props["node.description"].starts_with("venmic-loopback"))
        {
            return reject("is virt-mic loopback");
        }

        if (!options->include.empty() && !matches(options->include, node.props))
        {
            return reject("did not match include criteria");
        }

        if (matches(options->exclude, node.props))
        {
            return reject("matched exclude criteria");
        }

        if (default_speaker.has_value() && node.id == default_speaker->id)
        {
            return reject("is the default speaker");
        }

        auto ports = ports_of(node);

        if (ports.empty())
        {
            return reject("has no ports");
        }

        if (virt_mic.has_value() && virt_mic->chromium_source.id() == node.id)
        {
            return reject("is the virt-mic-source");
        }

        if (virt_mic.has_value() && virt_mic->loopback_receiver.id() == node.id)
        {
            return reject("is the virt-mic-receiver");
        }

        if (options->ignore_devices && !props["device.id"].empty())
        {
            return reject("is a device");
        }

        if (!options->include.empty())
        {
            return accept();
        }

        static const auto outputs = [](const auto &item)
        {
            return item.second.input.node;
        };

        const auto exists = [this](const auto &id)
        {
            return nodes.contains(id);
        };

        const auto info = [this](const auto &id)
        {
            return nodes[id];
        };

        const auto links   = links_of(node);
        const auto targets = links                            //
                             | std::views::transform(outputs) //
                             | std::views::filter(exists)     //
                             | std::views::transform(info)    //
                             | std::ranges::to<std::vector>();

        static const auto is_device = [](const auto &item)
        {
            return item.props.contains("device.id");
        };

        if (options->only_speakers && !std::ranges::any_of(targets, is_device))
        {
            return reject("does not link to speakers");
        }

        const auto speakers_known    = default_speaker.has_value() && default_speaker->id.has_value();
        static const auto extract_id = [](auto &&item)
        {
            return item.id;
        };

        if (options->only_default_speakers && !speakers_known)
        {
            return reject("default speakers are unknown");
        }

        if (options->only_default_speakers && !std::ranges::contains(targets, *default_speaker->id, extract_id))
        {
            return reject("does not link to default speakers");
        }

        return accept();
    }

    void patchbay::impl::link(const pw::node_info &from, const pw::node_info &to)
    {
        if (virt_links.contains(from.id))
        {
            virt_links.erase(from.id);
        }

        const auto capture  = std::format("venmic-loopback-capture-{}-{}", from.id, to.id);
        const auto playback = std::format("venmic-loopback-playback-{}-{}", from.id, to.id);

        auto loopback = context->load(pw::loopback_options{
            .capture =
                {
                    .name        = capture,
                    .description = capture,
                    .node        = from.id,
                },
            .playback =
                {
                    .name        = playback,
                    .description = playback,
                    .node        = to.id,
                },
            .props =
                {
                    {"node.dont-fallback", "true"},
                    {"node.dont-move", "true"},
                },
        });

        if (!loopback.has_value())
        {
            return logger::get()(warn, "[patchbay] (link) failed to create loopback ({} -> {}): {}", from.id, to.id,
                                 loopback.error().message());
        }

        virt_links.emplace(from.id, std::move(*loopback));

        logger::get()(info, "[patchbay] (link) created loopback {} -> {}", from.id, to.id);
    }

    patchbay::impl::map<pw::port_info> patchbay::impl::ports_of(const pw::node_info &info)
    {
        const auto node   = std::format("{}", info.id);
        const auto filter = [node](const auto &item)
        {
            auto props = item.second.props;
            return props["node.id"] == node;
        };

        return ports                        //
               | std::views::filter(filter) //
               | std::ranges::to<std::map>();
    }

    patchbay::impl::map<pw::link_info> patchbay::impl::links_of(const pw::node_info &info)
    {
        const auto filter = [&info](const auto &item)
        {
            return item.second.input.node == info.id || item.second.output.node == info.id;
        };

        return links                        //
               | std::views::filter(filter) //
               | std::ranges::to<std::map>();
    }

    template <>
    coco::stray patchbay::impl::handle(pw::node node)
    {
        const auto id = node.id();
        auto info     = node.info();
        auto props    = info.props;

        logger::get()(debug, "[patchbay] (handle) new node: {}", id);
        logger::get()(debug, "[patchbay] (handle) ├ node.name: {}", props["node.name"]);
        logger::get()(debug, "[patchbay] (handle) ├ application.name: {}", props["application.name"]);
        logger::get()(debug, "[patchbay] (handle) └ application.process.binary: {}", props["application.process.binary"]);

        if (default_speaker.has_value() && default_speaker->name == props["node.name"])
        {
            default_speaker->id = id;
            logger::get()("[patchbay] (handle) found node for default speaker: {}", id);
        }

        if (virt_mic.has_value() && should_link(info))
        {
            link(info, virt_mic->loopback_receiver.info());
        }

        co_await redirect(info);

        nodes[id] = std::move(info);

        auto *const raw = node.get();
        auto &listener  = bound.try_emplace(id, std::move(node), raw).first->second.listener;

        listener.on<pw::node_event::info>(
            [this, id](pw::node_info update)
            {
                const auto it = nodes.find(id);

                if (it == nodes.end() || !(update.change_mask & PW_NODE_CHANGE_MASK_PROPS))
                {
                    return;
                }

                it->second.props = std::move(update.props);

                if (!virt_mic.has_value() || virt_links.contains(id) || !should_link(it->second))
                {
                    return;
                }

                link(it->second, virt_mic->loopback_receiver.info());
            });
    }

    template <>
    coco::stray patchbay::impl::handle(pw::port port)
    {
        const auto id = port.id();
        auto info     = port.info();
        auto props    = info.props;

        auto raw_parent = props["node.id"];
        auto parent     = std::uint32_t{};

        logger::get()(trace, "[patchbay] (handle) new port: {}", id);
        logger::get()(trace, "[patchbay] (handle) └ parent: {}", raw_parent);

        if (std::from_chars(raw_parent.data(), raw_parent.data() + raw_parent.size(), parent).ec != std::errc{})
        {
            co_return logger::get()(trace, "[patchbay] (handle) could not parse parent of {} (\"{}\")", id, raw_parent);
        }

        ports[id]       = std::move(info);
        const auto node = nodes.find(parent);

        if (node == nodes.end())
        {
            co_return;
        }

        if (virt_mic.has_value() && should_link(node->second))
        {
            link(node->second, virt_mic->loopback_receiver.info());
        }

        co_await redirect(node->second);
    }

    template <>
    coco::stray patchbay::impl::handle(pw::link link)
    {
        const auto id = link.id();
        auto info     = link.info();
        auto props    = info.props;

        logger::get()(trace, "[patchbay] (handle) new link: {}", id);
        logger::get()(trace, "[patchbay] (handle) ├ from: {} (port: {})", info.output.node, info.output.port);
        logger::get()(trace, "[patchbay] (handle) └ to: {} (port: {})", info.input.node, info.input.port);

        const auto from = info.output.node;
        const auto to   = info.input.node;

        links[id] = std::move(info);

        if (!virt_mic.has_value())
        {
            co_return;
        }

        if (virt_links.contains(from) || virt_links.contains(to))
        {
            co_return;
        }

        if (const auto it = nodes.find(from); it != nodes.end() && should_link(it->second))
        {
            this->link(it->second, virt_mic->loopback_receiver.info());
        }

        if (const auto it = nodes.find(to); it != nodes.end() && should_link(it->second))
        {
            this->link(it->second, virt_mic->loopback_receiver.info());
        }

        logger::get()(debug, "[patchbay] (handle) refreshed nodes ({} -> {}) attached to {}", from, to, id);
    }

    struct pw_metadata_name // NOLINT(*-internal-linkage)
    {
        std::string name;
    };

    template <>
    coco::stray patchbay::impl::handle(pw::metadata metadata)
    {
        auto info  = metadata.properties();
        auto props = metadata.props();

        const auto id   = metadata.id();
        const auto name = props["metadata.name"];

        logger::get()(debug, "[patchbay] (handle) new metadata: {}", id);
        logger::get()(debug, "[patchbay] (handle) └ name: {}", name);

        if (name != "default")
        {
            co_return;
        }

        auto *const raw = metadata.get();
        meta.emplace(std::move(metadata), raw);

        const auto update = [this](const char *raw, pw::metadata_property prop)
        {
            if (!raw)
            {
                return 0;
            }

            const auto key = std::string_view{raw};

            if (key != "default.audio.sink")
            {
                return 0;
            }

            const auto parsed = glz::read_json<pw_metadata_name>(prop.value);

            if (!parsed.has_value())
            {
                logger::get()(warn, "[patchbay] (meta) failed to parse speaker");
                return 0;
            }

            const auto node = std::ranges::find_if(nodes,
                                                   [&](const auto &info)
                                                   {
                                                       auto props = info.second.props;
                                                       return props["node.name"] == parsed->name;
                                                   });

            default_speaker = speaker{
                .name = parsed->name,
            };

            if (node != nodes.end())
            {
                default_speaker->id = node->first;
            }

            logger::get()("[patchbay] (meta) found default speaker: {}", parsed->name);
            logger::get()("[patchbay] (meta) └ node: {}", node == nodes.end() ? "<pending>" : std::to_string(node->first));

            return 0;
        };

        meta->listener.on<pw::metadata_event::property>(update);
        update("default.audio.sink", info["default.audio.sink"]);

        co_return co_await redirect();
    }

    void patchbay::impl::add_global(pw::global global)
    {
        static const auto forward = []<typename T>(auto self, auto global, std::type_identity<T>) -> coco::stray
        {
            auto bound = co_await self->registry->template bind<T>(global.id);

            if (bound.has_value())
            {
                self->handle(std::move(*bound));
                co_return;
            }

            logger::get()(warn, "[patchbay] (add_global) failed to bind {}: {}", global.id, bound.error().message);
        };

        logger::get()(trace, "[patchbay] (add_global) new global {}: {}", global.id, global.type);

        if (global.type == pw::node::type)
        {
            forward(this, std::move(global), std::type_identity<pw::node>{});
        }
        else if (global.type == pw::port::type)
        {
            forward(this, std::move(global), std::type_identity<pw::port>{});
        }
        else if (global.type == pw::link::type)
        {
            forward(this, std::move(global), std::type_identity<pw::link>{});
        }
        else if (global.type == pw::metadata::type)
        {
            forward(this, std::move(global), std::type_identity<pw::metadata>{});
        }
    }

    void patchbay::impl::del_global(std::uint32_t id)
    {
        virt_links.erase(id);

        nodes.erase(id);
        bound.erase(id);
        ports.erase(id);
        links.erase(id);

        logger::get()(trace, "[patchbay] (del_global) removed global {}", id);
    }

    template <>
    coco::stray patchbay::impl::receive(cr_recipe::sender, vencord::link_options opts)
    {
        if (!virt_mic.has_value())
        {
            co_await create_mic(opts.mute);
        }

        cleanup(clean::without_mic);
        options.emplace(std::move(opts));

        co_await core->sync();

        const auto targets = nodes                                                           //
                             | std::views::values                                            //
                             | std::views::filter(std::bind_front(&impl::should_link, this)) //
                             | std::ranges::to<std::vector>();

        for (const auto &node : targets)
        {
            link(node, virt_mic->loopback_receiver.info());
        }

        co_await redirect();
    }

    template <>
    coco::stray patchbay::impl::receive(cr_recipe::sender, vencord::unlink)
    {
        co_return cleanup(clean::with_mic);
    }

    template <>
    coco::stray patchbay::impl::receive(cr_recipe::sender, vencord::unmute)
    {
        if (!virt_mic.has_value())
        {
            co_return;
        }

        co_await mute(virt_mic->loopback_receiver.info(), false);
    }

    template <>
    coco::stray patchbay::impl::receive(cr_recipe::sender, quit)
    {
        default_speaker.reset();
        cleanup(clean::with_mic);

        co_return loop->quit();
    }

    template <>
    coco::stray patchbay::impl::receive(cr_recipe::sender sender, vencord::list req)
    {
        using clock = std::chrono::system_clock;

        const auto desireable = [&req](const auto &item)
        {
            auto other = item.second.props;
            return std::ranges::all_of(req.props, [&](const auto &key) { return !other[key].empty(); });
        };

        static const auto can_output = [](const auto &item)
        {
            return item.second.output.max > 0;
        };

        logger::get()(debug, "[patchbay] (receive) listing nodes ({})", req.props);

        for (const auto start = clock::now(); clock::now() - start < 500ms && nodes.empty();)
        {
            logger::get()(debug, "[patchbay] (receive) no nodes available, syncing...");
            co_await core->sync();
        }

        const auto filtered = nodes                                    //
                              | std::ranges::views::filter(desireable) //
                              | std::ranges::views::filter(can_output) //
                              | std::ranges::to<std::vector>();

        logger::get()(debug, "[patchbay] (receive) found {} nodes", filtered.size());

        auto rtn = std::vector<node>{};

        for (const auto &[id, info] : filtered)
        {
            const auto bound = co_await registry->bind<pw::node>(id);

            if (!bound.has_value())
            {
                logger::get()(warn, "[patchbay] (receive) failed to refresh {}: {}", id, bound.error().message);
                continue;
            }

            rtn.emplace_back(bound->info().props);
        }

        sender.send(rtn);
    }

    void patchbay::impl::start(pw_recipe::receiver receiver, cr_recipe::sender sender)
    {
        const auto bail = [&sender]
        {
            sender.send(ready{false});
        };

        if (auto result = pw::main_loop::create())
        {
            loop = std::move(*result);
        }
        else
        {
            logger::get()(error, "could not create main_loop: {}", result.error().message());
            return bail();
        }

        // Loopback nodes inherit these, otherwise app capture (e.g. OBS) sees them as the host app
        auto props = pw::properties::create({
            {"application.name", "venmic"},
            {"application.process.binary", "venmic"},
        });

        if (auto *raw = pw_context_new(loop->loop(), std::move(props).release(), 0))
        {
            context = pw::context::from(raw, loop);
        }
        else
        {
            logger::get()(error, "could not create context: {}", std::strerror(errno));
            return bail();
        }

        if (auto result = pw::core::create(context))
        {
            core = std::move(*result);
        }
        else
        {
            logger::get()(error, "could not create core: {}", result.error().message());
            return bail();
        }

        if (auto result = pw::registry::create(core))
        {
            registry = std::move(*result);
        }
        else
        {
            logger::get()(error, "could not create registry: {}", result.error().message());
            return bail();
        }

        const auto callback = [this, &sender]<typename T>(T message)
        {
            logger::get()(trace, "[patchbay] received message {}", glz::type_name<T>);
            logger::get()(trace, "[patchbay] └ with content: {}", glz::write_json(message).value_or(""));
            receive(sender, std::move(message));
        };
        receiver.attach(loop, callback);

        auto listener = registry->listen();

        listener.on<pw::registry_event::global>(std::bind_front(&impl::add_global, this));
        listener.on<pw::registry_event::global_removed>(std::bind_front(&impl::del_global, this));

        sender.send(ready{true});
        loop->run();

        sender.send(quit{});
    }
} // namespace vencord
