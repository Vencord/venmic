#pragma once

#include "patchbay.hpp"
#include "message.hpp"

#include <thread>
#include <optional>
#include <unordered_map>

#include <coco/stray/stray.hpp>

#include <rohrkabel/global.hpp>
#include <rohrkabel/core/core.hpp>
#include <rohrkabel/registry/registry.hpp>

#include <rohrkabel/link/link.hpp>
#include <rohrkabel/port/port.hpp>
#include <rohrkabel/node/node.hpp>
#include <rohrkabel/node/events.hpp>

#include <rohrkabel/metadata/events.hpp>
#include <rohrkabel/metadata/metadata.hpp>

namespace vencord
{
    struct speaker
    {
        std::string name;
        std::optional<std::uint32_t> id;
    };

    struct metadata
    {
        pw::metadata value;
        pw::metadata_listener listener;
    };

    struct bound_node
    {
        pw::node value;
        pw::node_listener listener;
    };

    struct share_node
    {
        pw::node loopback_receiver; // Node for Loopbacks to connect to (has to be Virtual/Sink)
        pw::node chromium_source;   // Node for Chromium to stream from (has to be Virtual/Source)

      public:
        std::vector<pw::link> links;
    };

    enum class clean : std::uint8_t
    {
        without_mic = 0,
        with_mic    = 1,
    };

    struct patchbay::impl
    {
        template <typename T>
        using map = std::map<std::uint32_t, T>;

      public:
        std::unique_ptr<pw_recipe::sender> sender;
        std::unique_ptr<cr_recipe::receiver> receiver;

      private:
        std::shared_ptr<pw::main_loop> loop;
        std::shared_ptr<pw::context> context;
        std::shared_ptr<pw::core> core;
        std::optional<pw::registry> registry;

      private:
        std::optional<metadata> meta;
        std::optional<speaker> default_speaker;

      private:
        std::optional<vencord::link_options> options;
        std::shared_ptr<std::uint32_t> workaround_target;

      private:
        std::optional<share_node> virt_mic;
        std::unordered_map<std::uint32_t, pw::impl::mod> virt_links;

      private:
        std::unordered_map<std::uint32_t, pw::node_info> nodes;
        std::unordered_map<std::uint32_t, pw::port_info> ports;
        std::unordered_map<std::uint32_t, pw::link_info> links;
        std::unordered_map<std::uint32_t, bound_node> bound;

      private:
        std::jthread worker;

      public:
        impl();

      public:
        ~impl();

      private:
        void cleanup(clean);

      private:
        coco::task<std::optional<map<pw::port_info>>> await_ports(pw::node_info);

      private:
        coco::task<void> create_mic(bool);
        coco::task<void> mute(pw::node_info, bool);
        coco::task<void> redirect(std::optional<pw::node_info> = {});

      private:
        bool should_link(const pw::node_info &);
        void link(const pw::node_info &, const pw::node_info &);

      private:
        map<pw::port_info> ports_of(const pw::node_info &);
        map<pw::link_info> links_of(const pw::node_info &);

      private:
        template <typename T>
        coco::stray handle(T);

      private:
        void add_global(pw::global);
        void del_global(std::uint32_t);

      private:
        template <typename T>
        coco::stray receive(cr_recipe::sender, T);

      private:
        void start(pw_recipe::receiver, cr_recipe::sender);
    };
} // namespace vencord
