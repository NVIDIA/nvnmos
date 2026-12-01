/*
 * SPDX-FileCopyrightText: Copyright (c) 2022-2024 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 Portions of this software are derived from the following third party software.

 nmos-cpp: An NMOS C++ Implementation
 Copyright (c) 2017 Sony Corporation. All Rights Reserved.
 Licensed under the Apache License, Version 2.0 (the "License").
 */

#include "nvnmos.h"

#include <cstdlib>
#include <cstring>
#include <set>
#include <boost/algorithm/string/join.hpp>
#include <boost/algorithm/string/predicate.hpp>
#include <boost/range/adaptor/transformed.hpp>
#include <boost/range/algorithm/find.hpp>
#include <boost/range/algorithm/find_if.hpp>
#include <boost/range/iterator_range_core.hpp>
#include "cpprest/host_utils.h"
#include "nmos/asset.h"
#include "nmos/log_gate.h"
#include "nmos/mdns.h"
#include "nmos/model.h"
#include "nmos/node_server.h"
#include "nmos/process_utils.h"
#include "nmos/server.h"
#include "nvnmos_impl.h"

namespace utility
{
    inline string_t s2us(const char* s)
    {
        if (0 == s) return {};
        return conversions::to_string_t(s);
    }
}

namespace nvnmos
{
    class log_gate : public slog::base_gate
    {
    public:
        log_gate(NvNmosNodeServer* server, nmos_logging_callback callback, nmos::experimental::log_model& model)
            : server(server)
            , callback(callback)
            , model(model)
        {}

        virtual bool pertinent(slog::severity level) const
        {
            return callback && model.level <= level;
        }

        virtual void log(const slog::log_message& message) const
        {
            if (!callback) return;

            auto categories = nmos::get_categories_stash(message.stream());
            if (!pertinent(categories)) return;

            auto csv = boost::join(categories, ",");
            callback(server, csv.c_str(), message.level(), message.str().c_str());
        }

    private:
        // Matches nmos::experimental::log_gate::pertinent(categories) for
        // logging_categories (including '!' blocklist / allowlist rules).
        bool pertinent(const std::list<nmos::category>& categories) const
        {
            if (!model.settings.has_field(nmos::fields::logging_categories))
            {
                return true;
            }

            const auto& pertinent_categories = nmos::fields::logging_categories(model.settings);

            const auto is_negative = [](const web::json::value& category)
            {
                return boost::starts_with(category.as_string(), U("!"));
            };
            const bool default_pertinent = 0 != pertinent_categories.size()
                && pertinent_categories.end() == boost::range::find_if(pertinent_categories, [&](const web::json::value& category)
                {
                    return !is_negative(category);
                });

            if (categories.empty())
            {
                static const auto no_category_negative = web::json::value::string(U("!"));
                if (pertinent_categories.end() != boost::range::find(pertinent_categories, no_category_negative))
                {
                    return false;
                }

                static const auto no_category = web::json::value::string(utility::string_t());
                return default_pertinent || pertinent_categories.end() != boost::range::find(pertinent_categories, no_category);
            }

            if (categories.end() != boost::range::find_if(categories, [&](const nmos::category& c)
            {
                const auto category_negative = web::json::value::string(utility::s2us(("!" + c).c_str()));
                return pertinent_categories.end() != boost::range::find(pertinent_categories, category_negative);
            }))
            {
                return false;
            }

            return default_pertinent || categories.end() != boost::range::find_if(categories, [&](const nmos::category& c)
            {
                const auto category = web::json::value::string(utility::s2us(c.c_str()));
                return pertinent_categories.end() != boost::range::find(pertinent_categories, category);
            });
        }

        NvNmosNodeServer* server;
        nmos_logging_callback callback;
        nmos::experimental::log_model& model;
    };

    inline nmos::type type_from_side(NvNmosSide side)
    {
        switch (side)
        {
        case NVNMOS_SIDE_SENDER: return nmos::types::sender;
        case NVNMOS_SIDE_RECEIVER: return nmos::types::receiver;
        }
        throw std::logic_error("invalid NvNmosSide");
    }

    inline NvNmosSide side_from_type(const nmos::type& type)
    {
        if (nmos::types::sender == type) return NVNMOS_SIDE_SENDER;
        if (nmos::types::receiver == type) return NVNMOS_SIDE_RECEIVER;
        throw std::logic_error("nmos::type is neither sender nor receiver");
    }

    inline nmos::transport make_transport(NvNmosTransport transport)
    {
        switch (transport)
        {
        case NVNMOS_TRANSPORT_RTP: return nmos::transports::rtp;
        case NVNMOS_TRANSPORT_MXL: return nmos::transports::mxl;
        }
        throw std::logic_error("invalid NvNmosTransport");
    }

    inline nmos::type type_from_resource_type(NvNmosResourceType type)
    {
        switch (type)
        {
        case NVNMOS_RESOURCE_NODE: return nmos::types::node;
        case NVNMOS_RESOURCE_DEVICE: return nmos::types::device;
        case NVNMOS_RESOURCE_SOURCE: return nmos::types::source;
        case NVNMOS_RESOURCE_FLOW: return nmos::types::flow;
        case NVNMOS_RESOURCE_SENDER: return nmos::types::sender;
        case NVNMOS_RESOURCE_RECEIVER: return nmos::types::receiver;
        }
        throw std::logic_error("invalid NvNmosResourceType");
    }

    inline NvNmosResourceType resource_type_from_type(const nmos::type& type)
    {
        if (nmos::types::node == type) return NVNMOS_RESOURCE_NODE;
        if (nmos::types::device == type) return NVNMOS_RESOURCE_DEVICE;
        if (nmos::types::source == type) return NVNMOS_RESOURCE_SOURCE;
        if (nmos::types::flow == type) return NVNMOS_RESOURCE_FLOW;
        if (nmos::types::sender == type) return NVNMOS_RESOURCE_SENDER;
        if (nmos::types::receiver == type) return NVNMOS_RESOURCE_RECEIVER;
        throw std::logic_error("invalid nmos::type");
    }

    inline void check_annotation_update(NvNmosUpdate update, const char* what)
    {
        switch (update)
        {
        case NVNMOS_UPDATE_UNCHANGED:
        case NVNMOS_UPDATE_RESET:
        case NVNMOS_UPDATE_SET:
            return;
        }
        throw std::invalid_argument(std::string("invalid annotation ") + what);
    }

    inline utility::string_t annotation_tag_key(const NvNmosTag& tag)
    {
        if (!tag.key || 0 == tag.key[0])
        {
            throw std::invalid_argument("invalid annotation tag key");
        }
        const auto key = utility::s2us(tag.key);
        if (impl::is_read_only_annotation_tag(key))
        {
            throw std::invalid_argument("read-only annotation tag");
        }
        return key;
    }

    inline web::json::value annotation_tag_values(const NvNmosTag& tag)
    {
        using web::json::value;

        if (tag.num_values > 0 && !tag.values)
        {
            throw std::invalid_argument("invalid annotation tag values");
        }
        auto values = value::array();
        for (unsigned int j = 0; j < tag.num_values; ++j)
        {
            if (!tag.values[j])
            {
                throw std::invalid_argument("invalid annotation tag value");
            }
            values[j] = value::string(utility::s2us(tag.values[j]));
        }
        return values;
    }

    // JSON merge-patch for an annotation. An unchanged member is left out and
    // not read. SET writes the value. RESET writes JSON null.
    web::json::value make_annotation_patch(const NvNmosAnnotation* annotation)
    {
        using web::json::value;

        if (!annotation) throw std::invalid_argument("invalid annotation");
        check_annotation_update(annotation->label_update, "label update");
        check_annotation_update(annotation->description_update, "description update");
        check_annotation_update(annotation->tags_update, "tags update");

        auto patch = value::object();
        if (NVNMOS_UPDATE_RESET == annotation->label_update)
        {
            patch[nmos::fields::label] = value::null();
        }
        else if (NVNMOS_UPDATE_SET == annotation->label_update)
        {
            if (!annotation->label) throw std::invalid_argument("invalid annotation label");
            patch[nmos::fields::label] = value::string(utility::s2us(annotation->label));
        }
        if (NVNMOS_UPDATE_RESET == annotation->description_update)
        {
            patch[nmos::fields::description] = value::null();
        }
        else if (NVNMOS_UPDATE_SET == annotation->description_update)
        {
            if (!annotation->description) throw std::invalid_argument("invalid annotation description");
            patch[nmos::fields::description] = value::string(utility::s2us(annotation->description));
        }
        if (NVNMOS_UPDATE_RESET == annotation->tags_update)
        {
            patch[nmos::fields::tags] = value::null();
        }
        else if (NVNMOS_UPDATE_SET == annotation->tags_update)
        {
            if (annotation->num_tags > 0 && !annotation->tags)
            {
                throw std::invalid_argument("invalid annotation tags");
            }

            std::set<utility::string_t> keys;
            auto tags = value::object();
            for (unsigned int i = 0; i < annotation->num_tags; ++i)
            {
                const auto& tag = annotation->tags[i];
                check_annotation_update(tag.values_update, "values update");
                if (NVNMOS_UPDATE_UNCHANGED == tag.values_update)
                {
                    continue;
                }
                const auto key = annotation_tag_key(tag);
                if (!keys.insert(key).second)
                {
                    throw std::invalid_argument("duplicate annotation tag key");
                }
                tags[key] = NVNMOS_UPDATE_SET == tag.values_update
                    ? annotation_tag_values(tag) : value::null();
            }
            patch[nmos::fields::tags] = std::move(tags);
        }
        return patch;
    }

    // Annotation applied when a resource is created. A null pointer applies
    // nothing. JSON null in the patch is a reset, which create rejects.
    web::json::value make_annotation(const NvNmosAnnotation* annotation)
    {
        using web::json::value;

        if (!annotation) return value::object();
        auto patch = make_annotation_patch(annotation);
        for (const auto& field : patch.as_object())
        {
            if (field.second.is_null())
            {
                throw std::invalid_argument("annotation reset at create");
            }
            if (!field.second.is_object()) continue;
            for (const auto& tag : field.second.as_object())
            {
                if (tag.second.is_null())
                {
                    throw std::invalid_argument("annotation reset at create");
                }
            }
        }
        return patch;
    }

    channelmapping_config make_channelmapping_config(const NvNmosChannelMappingConfig& mapping)
    {
        if (!mapping.inputs || !mapping.outputs) throw std::logic_error("invalid channel mapping config");

        channelmapping_config config;
        config.inputs.reserve(mapping.num_inputs);
        for (size_t index = 0; index < mapping.num_inputs; ++index)
        {
            const auto& in = mapping.inputs[index];
            channelmapping_input input;
            input.id = utility::s2us(in.id);
            input.name = utility::s2us(in.name);
            input.description = utility::s2us(in.description);
            input.channel_labels.reserve(in.num_channel_labels);
            for (size_t ch = 0; ch < in.num_channel_labels; ++ch)
            {
                input.channel_labels.push_back(utility::s2us(in.channel_labels[ch]));
            }
            input.parent_name = utility::s2us(in.parent_name);
            input.parent_type = NVNMOS_CHANNELMAPPING_PARENT_TYPE_SOURCE == in.parent_type ? nmos::types::source : nmos::types::receiver;
            input.reordering = 0 != in.block_size ? in.reordering : true;
            input.block_size = 0 != in.block_size ? in.block_size : 1;
            config.inputs.push_back(std::move(input));
        }

        config.outputs.reserve(mapping.num_outputs);
        for (size_t index = 0; index < mapping.num_outputs; ++index)
        {
            const auto& out = mapping.outputs[index];
            channelmapping_output output;
            output.id = utility::s2us(out.id);
            output.name = utility::s2us(out.name);
            output.description = utility::s2us(out.description);
            output.channel_labels.reserve(out.num_channel_labels);
            for (size_t ch = 0; ch < out.num_channel_labels; ++ch)
            {
                output.channel_labels.push_back(utility::s2us(out.channel_labels[ch]));
            }
            output.sender_name = utility::s2us(out.sender_name);
            if (out.routable_inputs && 0 != out.num_routable_inputs)
            {
                output.routable_inputs.reserve(out.num_routable_inputs);
                for (size_t ri = 0; ri < out.num_routable_inputs; ++ri)
                {
                    output.routable_inputs.push_back(utility::s2us(out.routable_inputs[ri]));
                }
            }
            config.outputs.push_back(std::move(output));
        }

        return config;
    }

    channelmapping_active_map make_channelmapping_active_map(const NvNmosChannelMappingActiveMapEntry* active_map, size_t num_active_map)
    {
        if (!active_map && 0 != num_active_map) throw std::logic_error("invalid channel mapping active map");

        channelmapping_active_map entries;
        entries.reserve(num_active_map);
        for (size_t index = 0; index < num_active_map; ++index)
        {
            entries.push_back(std::make_pair(
                utility::s2us(active_map[index].input_id),
                active_map[index].input_channel));
        }
        return entries;
    }

    class server
    {
    public:
        server(const NvNmosNodeConfig& config, NvNmosNodeServer* server);
        ~server();

        void add_receiver(const NvNmosReceiverConfig& config);
        void remove_receiver(const std::string& receiver_name);
        void add_sender(const NvNmosSenderConfig& config);
        void remove_sender(const std::string& sender_name);

        void add_channelmapping(const std::string& name, const NvNmosChannelMappingConfig& mapping);
        void remove_channelmapping(const std::string& name);

        void activate_connection(const nmos::type& type, const std::string& name, const std::string& transport_file);
        void activate_channelmapping(const std::string& name, const std::string& output_id, const NvNmosChannelMappingActiveMapEntry* active_map, size_t num_active_map);

        void update_annotation(const nmos::type& type, const std::string& name, const NvNmosAnnotation* annotation);

        nmos::id node_id() const;
        nmos::id device_id() const;
        nmos::id sender_id(const std::string& sender_name) const;
        nmos::id receiver_id(const std::string& receiver_name) const;
        nmos::id source_id(const std::string& source_name) const;
        nmos::id flow_id(const std::string& sender_name) const;

    private:
        static nmos::settings make_settings(const NvNmosNodeConfig& config);
        void log_current_exception();

        nmos::node_model node_model;
        nmos::experimental::log_model log_model;
        log_gate gate;

        nmos::experimental::node_implementation node_implementation;
        std::unique_ptr<nmos::server> node_server;
    };

    server::server(const NvNmosNodeConfig& config, NvNmosNodeServer* server)
        : gate(server, config.log_callback, log_model)
    {
        using web::json::value_of;

        try
        {
            // Prepare settings

            node_model.settings = make_settings(config);

            log_model.settings = node_model.settings;
            log_model.level = nmos::fields::logging_level(log_model.settings);

            slog::log<slog::severities::info>(gate, SLOG_FLF) << "Starting NvNmos node";

            // Log the process ID and initial settings

            slog::log<slog::severities::info>(gate, SLOG_FLF) << "Process ID: " << nmos::details::get_process_id();
            slog::log<slog::severities::info>(gate, SLOG_FLF) << "Build settings: " << nmos::get_build_settings_info();
            slog::log<slog::severities::info>(gate, SLOG_FLF) << "Initial settings: " << node_model.settings.serialize();

            // Set up the callbacks between the node server and the underlying implementation

            const auto& connection_activated = config.connection_activated;
            const auto& channelmapping_activated = config.channelmapping_activated;
            const auto& annotation_updated = config.annotation_updated;
            auto connection_activated_handler = [connection_activated, server](const nmos::type& type, const nvnmos::name& name_, const std::string& transport_file)
            {
                if (!connection_activated) return;
                const auto side = nvnmos::side_from_type(type);
                const auto name = utility::us2s(name_);
                const bool success = connection_activated(server, side, name.c_str(), !transport_file.empty() ? transport_file.c_str() : 0);
                if (!success)
                {
                    throw std::runtime_error("Activation failed for " + utility::us2s(type.name) + ": " + name);
                }
            };
            auto channelmapping_activated_handler = [channelmapping_activated, server](const nvnmos::name& name_, const nmos::channelmapping_id& output_id_, const channelmapping_active_map& active_map_)
            {
                if (!channelmapping_activated) return;
                const auto name = utility::us2s(name_);
                const auto output_id = utility::us2s(output_id_);
                std::vector<std::string> input_ids;
                std::vector<NvNmosChannelMappingActiveMapEntry> active_map(active_map_.size());
                input_ids.reserve(active_map_.size());
                for (size_t index = 0; index < active_map_.size(); ++index)
                {
                    if (!active_map_[index].first.empty())
                    {
                        input_ids.push_back(utility::us2s(active_map_[index].first));
                        active_map[index].input_id = input_ids.back().c_str();
                    }
                    else
                    {
                        active_map[index].input_id = nullptr;
                    }
                    active_map[index].input_channel = active_map_[index].second;
                }
                const bool success = channelmapping_activated(server, name.c_str(), output_id.c_str(), active_map.empty() ? nullptr : active_map.data(), active_map.size());
                if (!success)
                {
                    throw std::runtime_error("Channel mapping activation failed for " + name + " output " + output_id);
                }
            };
            auto annotation_updated_handler = [annotation_updated, server](const nmos::resource& resource, const web::json::value& merged, const web::json::value& patch)
            {
                if (!annotation_updated) return;

                NvNmosAnnotation annotation{};
                // The operation comes from the PATCH. The value is the effective
                // string after the merge, including a restored default.
                std::string label = utility::us2s(merged.at(nmos::fields::label).as_string());
                std::string description = utility::us2s(merged.at(nmos::fields::description).as_string());
                annotation.label = label.c_str();
                annotation.description = description.c_str();
                if (patch.has_field(nmos::fields::label))
                {
                    annotation.label_update = !patch.at(nmos::fields::label).is_null()
                        ? NVNMOS_UPDATE_SET : NVNMOS_UPDATE_RESET;
                }
                if (patch.has_field(nmos::fields::description))
                {
                    annotation.description_update = !patch.at(nmos::fields::description).is_null()
                        ? NVNMOS_UPDATE_SET : NVNMOS_UPDATE_RESET;
                }

                std::set<utility::string_t> written_keys;
                if (patch.has_field(nmos::fields::tags))
                {
                    if (!patch.at(nmos::fields::tags).is_null())
                    {
                        annotation.tags_update = NVNMOS_UPDATE_SET;
                        for (const auto& field : patch.at(nmos::fields::tags).as_object())
                        {
                            if (!field.second.is_null()) written_keys.insert(field.first);
                        }
                    }
                    else
                    {
                        annotation.tags_update = NVNMOS_UPDATE_RESET;
                    }
                }

                std::vector<std::string> tag_keys;
                std::vector<std::vector<std::string>> tag_value_strings;
                std::vector<std::vector<const char*>> tag_value_ptrs;
                std::vector<NvNmosTag> tags;
                if (NVNMOS_UPDATE_RESET != annotation.tags_update)
                {
                    const auto& merged_tags = merged.at(nmos::fields::tags).as_object();
                    for (const auto& field : merged_tags)
                    {
                        if (impl::is_read_only_annotation_tag(field.first)) continue;
                        tag_keys.push_back(utility::us2s(field.first));
                        std::vector<std::string> values;
                        for (const auto& value : field.second.as_array())
                        {
                            values.push_back(utility::us2s(value.as_string()));
                        }
                        tag_value_strings.push_back(std::move(values));
                    }
                    tag_value_ptrs.resize(tag_value_strings.size());
                    tags.resize(tag_keys.size());
                    for (size_t i = 0; i < tag_keys.size(); ++i)
                    {
                        tag_value_ptrs[i].reserve(tag_value_strings[i].size());
                        for (const auto& value : tag_value_strings[i])
                        {
                            tag_value_ptrs[i].push_back(value.c_str());
                        }
                        tags[i].key = tag_keys[i].c_str();
                        tags[i].values_update = written_keys.count(utility::s2us(tag_keys[i])) ? NVNMOS_UPDATE_SET : NVNMOS_UPDATE_UNCHANGED;
                        tags[i].values = tag_value_ptrs[i].empty() ? nullptr : tag_value_ptrs[i].data();
                        tags[i].num_values = (unsigned int)tag_value_ptrs[i].size();
                    }
                }

                annotation.tags = !tags.empty() ? tags.data() : nullptr;
                annotation.num_tags = (unsigned int)tags.size();

                const auto type = resource_type_from_type(resource.type);
                std::string name;
                if (NVNMOS_RESOURCE_NODE != type && NVNMOS_RESOURCE_DEVICE != type)
                {
                    const auto& names = nvnmos::fields::name(resource.data.at(nmos::fields::tags)).as_array();
                    if (!web::json::empty(names))
                    {
                        name = utility::us2s(web::json::front(names).as_string());
                    }
                }

                if (!annotation_updated(server, type, !name.empty() ? name.c_str() : nullptr, &annotation))
                {
                    throw std::runtime_error("Annotation not accepted for " + utility::us2s(resource.type.name) + ": " + utility::us2s(resource.id) + (!name.empty() ? " (" + name + ")" : ""));
                }
            };
            node_implementation = make_node_implementation(node_model, connection_activated_handler, channelmapping_activated_handler, annotation_updated_handler, gate);

            // Set up the node server

            node_server.reset(new nmos::server(nmos::experimental::make_node_server(node_model, node_implementation, log_model, gate)));

            // Disable TRACE method

            for (auto& http_listener : node_server->http_listeners)
            {
                http_listener.support(web::http::methods::TRCE, [](web::http::http_request req) { req.reply(web::http::status_codes::MethodNotAllowed); });
            }

            // Set up the node resources, etc.

            node_implementation_init(node_model, make_annotation(config.node_annotation), make_annotation(config.device_annotation), gate);

            {
                const auto urls = impl::make_api_base_urls(node_model.settings);
                slog::log<slog::severities::info>(gate, SLOG_FLF) << "Created " << std::make_pair(node_id(), nmos::types::node) << ": " << urls.first << " " << urls.second;
            }

            for (auto& receiver : boost::make_iterator_range_n(config.receivers, config.num_receivers))
            {
                if (!receiver.transport_file) throw std::logic_error("invalid receiver config");
                node_implementation_add_receiver(node_model, make_transport(receiver.transport), receiver.transport_file, make_annotation(receiver.receiver_annotation), gate);
            }

            for (auto& sender : boost::make_iterator_range_n(config.senders, config.num_senders))
            {
                if (!sender.transport_file) throw std::logic_error("invalid sender config");
                node_implementation_add_sender(node_model, make_transport(sender.transport), sender.transport_file, make_annotation(sender.source_annotation), make_annotation(sender.flow_annotation), make_annotation(sender.sender_annotation), gate);
            }

            // Open the API ports and start up node operation (including the DNS-SD advertisements)

            slog::log<slog::severities::info>(gate, SLOG_FLF) << "Preparing for connections";

            node_server->open().wait();

            slog::log<slog::severities::info>(gate, SLOG_FLF) << "Ready for connections";
        }
        catch (...)
        {
            log_current_exception();
            throw;
        }
    }

    server::~server()
    {
        if (!node_server) return;
        try
        {
            slog::log<slog::severities::info>(gate, SLOG_FLF) << "Closing connections";

            node_server->close().wait();
        }
        catch (...)
        {
            log_current_exception();
        }

        try
        {
            slog::log<slog::severities::info>(gate, SLOG_FLF) << "Destroyed " << std::make_pair(node_id(), nmos::types::node);
        }
        catch (...) {}

        slog::log<slog::severities::info>(gate, SLOG_FLF) << "Stopping NvNmos node";
    }

    static const nmos::id seed_namespace_id = U("18daddcf-a234-4f59-808a-dbf6a42e17bb");

    bool experimental_settings_enabled()
    {
        const char* value = std::getenv("NVNMOS_EXPERIMENTAL_SETTINGS");
        if (0 == value || 0 == *value) return false;
        return boost::iequals(value, "1")
            || boost::iequals(value, "true")
            || boost::iequals(value, "on")
            || boost::iequals(value, "yes");
    }

    inline std::pair<utility::string_t, utility::string_t> make_host_name_domain(const char* host_name_, const char* domain_)
    {
        // if the host name is not specified, start with the bare (system) host name
        const auto host_name = 0 != host_name_ && 0 != *host_name_ ? utility::s2us(host_name_) : web::hosts::experimental::host_name();
        const auto dot = host_name.find(U('.'));
        // if the domain is not specified, get it from the specified fully-qualified host name or use the default (system) domain
        const auto domain = 0 != domain_ && 0 != *domain_ ? utility::s2us(domain_) : utility::string_t::npos != dot ? host_name.substr(dot + 1) : nmos::get_domain({});
        // if the host name is not fully-qualified, append the domain
        return std::make_pair(utility::string_t::npos != dot ? host_name : host_name + U('.') + domain, domain);
    }

    nmos::settings server::make_settings(const NvNmosNodeConfig& config)
    {
        using web::json::value_from_elements;
        using web::json::value_of;

        nmos::settings settings;

        const auto domain = 0 != config.network_services ? config.network_services->domain : 0;
        const auto host_name_domain = make_host_name_domain(config.host_name, domain);
        web::json::insert(settings, std::make_pair(nmos::fields::host_name, host_name_domain.first));
        web::json::insert(settings, std::make_pair(nmos::fields::domain, host_name_domain.second));

        // a local domain is browsed via mDNS only; any other domain specified explicitly, or by a configured fully-qualified
        // host name, is browsed via unicast DNS-SD only, so that a failure of unicast DNS-SD cannot lead to registration with
        // a Registry found via mDNS; an automatic domain, including one from a fully-qualified system host name, is browsed
        // via unicast DNS-SD with fallback to mDNS, per VSF TR-10-9 Section 15
        const bool local_domain = boost::iequals(host_name_domain.second, U("local")) || boost::iequals(host_name_domain.second, U("local."));
        const bool explicit_domain = (0 != domain && 0 != *domain) || (0 != config.host_name && boost::algorithm::contains(config.host_name, "."));
        web::json::insert(settings, std::make_pair(nmos::fields::dns_sd_browse_mode, local_domain ? 2 /* mdns */ : explicit_domain ? 1 /* unicast */ : 0 /* both */));

        if (0 != config.label)
        {
            web::json::insert(settings, std::make_pair(nvnmos::fields::node_label, utility::s2us(config.label)));
            web::json::insert(settings, std::make_pair(nvnmos::fields::device_label, utility::s2us(config.label)));
        }
        else if (0 != config.asset_tags)
        {
            const auto& asset = *config.asset_tags;
            const auto asset_label = boost::algorithm::join(
                std::initializer_list<const char*>{ asset.manufacturer, asset.product, asset.instance_id } | boost::adaptors::transformed([](const char* s)
                {
                    return utility::s2us(s);
                }), L" "
            );
            web::json::insert(settings, std::make_pair(nvnmos::fields::node_label, asset_label));
            web::json::insert(settings, std::make_pair(nvnmos::fields::device_label, asset_label));
        }

        if (0 != config.description)
        {
            web::json::insert(settings, std::make_pair(nvnmos::fields::node_description, utility::s2us(config.description)));
            web::json::insert(settings, std::make_pair(nvnmos::fields::device_description, utility::s2us(config.description)));
        }
        else if (0 != config.asset_tags)
        {
            const auto& asset = *config.asset_tags;
            const auto asset_description = boost::algorithm::join(boost::make_iterator_range_n(asset.functions, asset.num_functions)
                | boost::adaptors::transformed([&](const char* function)
            {
                return utility::s2us(function);
            }), L", ");
            web::json::insert(settings, std::make_pair(nvnmos::fields::node_description, asset_description));
            web::json::insert(settings, std::make_pair(nvnmos::fields::device_description, asset_description));
        }

        if (0 != config.host_addresses && 0 != config.num_host_addresses)
        {
            const auto host_addresses = boost::copy_range<std::vector<utility::string_t>>(boost::make_iterator_range_n(config.host_addresses, config.num_host_addresses)
                | boost::adaptors::transformed([&](const char* host_address)
            {
                return utility::s2us(host_address);
            }));
            web::json::insert(settings, std::make_pair(nmos::fields::host_addresses, value_from_elements(host_addresses)));
        }

        web::json::insert(settings, std::make_pair(nmos::experimental::fields::href_mode, 3));

        if (0 != config.http_port)
        {
            web::json::insert(settings, std::make_pair(nmos::fields::http_port, config.http_port));
        }
        // nmos-cpp mounts these when the port is non-negative; nvnmos does not
        // implement IS-07 Events, IS-12 NCP, or IS-14 Configuration.
        web::json::insert(settings, std::make_pair(nmos::fields::events_port, -1));
        web::json::insert(settings, std::make_pair(nmos::fields::events_ws_port, -1));
        web::json::insert(settings, std::make_pair(nmos::fields::control_protocol_ws_port, -1));
        web::json::insert(settings, std::make_pair(nmos::fields::configuration_port, -1));
        // IS-05 and IS-08 still run when their callbacks are null; IS-13 is mounted only when annotation_updated is set.
        if (!config.annotation_updated)
        {
            web::json::insert(settings, std::make_pair(nmos::fields::annotation_port, -1));
        }
        // nmos-cpp experimental Settings API (GET/PATCH /settings/all) is a debug
        // backdoor on the Node HTTP port. Off unless NVNMOS_EXPERIMENTAL_SETTINGS
        // is 1/true/on/yes (process environment of whoever loads libnvnmos).
        if (!experimental_settings_enabled())
        {
            web::json::insert(settings, std::make_pair(nmos::experimental::fields::settings_port, -1));
        }

        if (0 != config.asset_tags)
        {
            const auto& asset = *config.asset_tags;
            const auto manufacturer = utility::s2us(asset.manufacturer);
            const auto product = utility::s2us(asset.product);
            const auto instance_id = utility::s2us(asset.instance_id);
            const auto functions = boost::copy_range<std::vector<utility::string_t>>(boost::make_iterator_range_n(asset.functions, asset.num_functions)
                | boost::adaptors::transformed([&](const char* function)
            {
                return utility::s2us(function);
            }));
            web::json::insert(settings, std::make_pair(nvnmos::fields::node_tags, value_of({
                { nmos::fields::asset_manufacturer, value_of({ manufacturer }) },
                { nmos::fields::asset_product_name, value_of({ product }) },
                { nmos::fields::asset_instance_id, value_of({ instance_id }) }
            })));
            web::json::insert(settings, std::make_pair(nvnmos::fields::device_tags, value_of({
                { nmos::fields::asset_manufacturer, value_of({ manufacturer }) },
                { nmos::fields::asset_product_name, value_of({ product }) },
                { nmos::fields::asset_instance_id, value_of({ instance_id }) },
                { nmos::fields::asset_function, value_from_elements(functions) }
            })));
        }

        if (0 != config.seed)
        {
            auto seed_id = nmos::make_repeatable_id(seed_namespace_id, utility::s2us(config.seed));
            web::json::insert(settings, std::make_pair(nmos::experimental::fields::seed_id, std::move(seed_id)));
        }

        {
            web::json::insert(settings, std::make_pair(nmos::fields::logging_level, config.log_level));
        }

        // null: omit logging_categories (log everything); non-null: insert
        // that array (length 0 => log nothing)
        if (0 != config.log_categories)
        {
            auto categories = value_from_elements(boost::make_iterator_range_n(config.log_categories, config.num_log_categories) | boost::adaptors::transformed([](const char* category)
            {
                if (!category) throw std::logic_error("invalid log category");
                return utility::s2us(category);
            }));
            web::json::insert(settings, std::make_pair(nmos::fields::logging_categories, std::move(categories)));
        }

        if (0 != config.network_services)
        {
            const auto& services = *config.network_services;
            // treat an empty string like null
            const auto null_if_empty = [](const char* s) { return 0 != s && 0 != *s ? s : nullptr; };
            const auto registration_address = null_if_empty(services.registration_address);
            const auto registration_version = null_if_empty(services.registration_version);
            const auto system_address = null_if_empty(services.system_address);
            const auto system_version = null_if_empty(services.system_version);

            if (0 != registration_address)
            {
                web::json::insert(settings, std::make_pair(nmos::fields::registry_address, utility::s2us(registration_address)));
            }
            // disable DNS-SD when a fixed registration_address is specified (or port 65535 without registration_address)
            if (0 != registration_address || 65535 == services.registration_port)
            {
                // disable DNS-SD discovery
                web::json::insert(settings, std::make_pair(nmos::fields::highest_pri, nmos::service_priorities::no_priority));
                // disable DNS-SD advertisement
                web::json::insert(settings, std::make_pair(nmos::fields::pri, nmos::service_priorities::no_priority));
            }
            // default to port 80 when port 0 is specified (or port 65535 without registration_address)
            web::json::insert(settings, std::make_pair(nmos::fields::registration_port, 0 != services.registration_port && (0 != registration_address || 65535 != services.registration_port) ? services.registration_port : 80));
            if (0 != registration_version)
            {
                web::json::insert(settings, std::make_pair(nmos::fields::registry_version, utility::s2us(registration_version)));
            }

            if (0 != system_address)
            {
                web::json::insert(settings, std::make_pair(nmos::fields::system_address, utility::s2us(system_address)));
            }
            web::json::insert(settings, std::make_pair(nmos::fields::system_port, 0 != services.system_port ? services.system_port : 80));
            if (0 != system_version)
            {
                web::json::insert(settings, std::make_pair(nmos::fields::system_version, utility::s2us(system_version)));
            }
        }

        nmos::insert_node_default_settings(settings);

        return settings;
    }

    void server::log_current_exception()
    {
        try
        {
            throw;
        }
        catch (const node_implementation_exception&)
        {
            // node implementation writes the log message
        }
        catch (const web::json::json_exception& e)
        {
            slog::log<slog::severities::error>(gate, SLOG_FLF) << "JSON error: " << e.what();
        }
        catch (const web::http::http_exception& e)
        {
            slog::log<slog::severities::error>(gate, SLOG_FLF) << "HTTP error: " << e.what() << " [" << e.error_code() << "]";
        }
        catch (const web::websockets::websocket_exception& e)
        {
            slog::log<slog::severities::error>(gate, SLOG_FLF) << "WebSocket error: " << e.what() << " [" << e.error_code() << "]";
        }
        catch (const std::ios_base::failure& e)
        {
            slog::log<slog::severities::error>(gate, SLOG_FLF) << "File error: " << e.what();
        }
        catch (const std::system_error& e)
        {
            slog::log<slog::severities::error>(gate, SLOG_FLF) << "System error: " << e.what() << " [" << e.code() << "]";
        }
        catch (const std::logic_error& e)
        {
            // caller error, e.g. invalid argument to the libnvnmos API
            slog::log<slog::severities::error>(gate, SLOG_FLF) << "Logic error: " << e.what();
        }
        catch (const std::runtime_error& e)
        {
            slog::log<slog::severities::error>(gate, SLOG_FLF) << "Implementation error: " << e.what();
        }
        catch (const std::exception& e)
        {
            slog::log<slog::severities::error>(gate, SLOG_FLF) << "Unexpected exception: " << e.what();
        }
        catch (...)
        {
            slog::log<slog::severities::severe>(gate, SLOG_FLF) << "Unexpected unknown exception";
        }
    }

    void server::add_receiver(const NvNmosReceiverConfig& config)
    {
        using web::json::value_of;

        try
        {
            if (!config.transport_file) throw std::logic_error("invalid receiver config");
            node_implementation_add_receiver(node_model, make_transport(config.transport), config.transport_file, make_annotation(config.receiver_annotation), gate);
        }
        catch (...)
        {
            log_current_exception();
            throw;
        }
    }

    void server::remove_receiver(const std::string& receiver_name)
    {
        try
        {
            node_implementation_remove_receiver(node_model, utility::s2us(receiver_name), gate);
        }
        catch (...)
        {
            log_current_exception();
            throw;
        }
    }

    void server::add_sender(const NvNmosSenderConfig& config)
    {
        using web::json::value_of;

        try
        {
            if (!config.transport_file) throw std::logic_error("invalid sender config");
            node_implementation_add_sender(node_model, make_transport(config.transport), config.transport_file, make_annotation(config.source_annotation), make_annotation(config.flow_annotation), make_annotation(config.sender_annotation), gate);
        }
        catch (...)
        {
            log_current_exception();
            throw;
        }
    }

    void server::remove_sender(const std::string& sender_name)
    {
        try
        {
            node_implementation_remove_sender(node_model, utility::s2us(sender_name), gate);
        }
        catch (...)
        {
            log_current_exception();
            throw;
        }
    }

    void server::add_channelmapping(const std::string& name, const NvNmosChannelMappingConfig& mapping)
    {
        try
        {
            node_implementation_add_channelmapping(node_model, utility::s2us(name), make_channelmapping_config(mapping), gate);
        }
        catch (...)
        {
            log_current_exception();
            throw;
        }
    }

    void server::remove_channelmapping(const std::string& name)
    {
        try
        {
            node_implementation_remove_channelmapping(node_model, utility::s2us(name), gate);
        }
        catch (...)
        {
            log_current_exception();
            throw;
        }
    }

    void server::activate_connection(const nmos::type& type, const std::string& name, const std::string& transport_file)
    {
        try
        {
            node_implementation_activate_connection(node_model, type, utility::s2us(name), transport_file, gate);
        }
        catch (...)
        {
            log_current_exception();
            throw;
        }
    }

    void server::update_annotation(const nmos::type& type, const std::string& name, const NvNmosAnnotation* annotation)
    {
        try
        {
            const auto patch = make_annotation_patch(annotation);
            const bool node_or_device = nmos::types::node == type || nmos::types::device == type;
            if (node_or_device == !name.empty())
            {
                throw std::invalid_argument("invalid annotation resource name");
            }
            node_implementation_update_annotation(node_model, node_implementation.merge_annotation_patch, type, utility::s2us(name), patch, gate);
        }
        catch (...)
        {
            log_current_exception();
            throw;
        }
    }

    void server::activate_channelmapping(const std::string& name, const std::string& output_id, const NvNmosChannelMappingActiveMapEntry* active_map, size_t num_active_map)
    {
        try
        {
            node_implementation_activate_channelmapping(node_model, utility::s2us(name), utility::s2us(output_id), make_channelmapping_active_map(active_map, num_active_map), gate);
        }
        catch (...)
        {
            log_current_exception();
            throw;
        }
    }

    nmos::id server::node_id() const
    {
        auto lock = node_model.read_lock();
        return impl::make_id(nmos::experimental::fields::seed_id(node_model.settings), nmos::types::node);
    }

    nmos::id server::device_id() const
    {
        auto lock = node_model.read_lock();
        return impl::make_id(nmos::experimental::fields::seed_id(node_model.settings), nmos::types::device);
    }

    nmos::id server::sender_id(const std::string& sender_name) const
    {
        auto lock = node_model.read_lock();
        const auto candidate = impl::make_id(nmos::experimental::fields::seed_id(node_model.settings), nmos::types::sender, utility::s2us(sender_name));
        if (node_model.node_resources.end() == nmos::find_resource(node_model.node_resources, { candidate, nmos::types::sender })) return {};
        return candidate;
    }

    nmos::id server::receiver_id(const std::string& receiver_name) const
    {
        auto lock = node_model.read_lock();
        const auto candidate = impl::make_id(nmos::experimental::fields::seed_id(node_model.settings), nmos::types::receiver, utility::s2us(receiver_name));
        if (node_model.node_resources.end() == nmos::find_resource(node_model.node_resources, { candidate, nmos::types::receiver })) return {};
        return candidate;
    }

    nmos::id server::source_id(const std::string& source_name) const
    {
        auto lock = node_model.read_lock();
        const auto candidate = impl::make_id(nmos::experimental::fields::seed_id(node_model.settings), nmos::types::source, utility::s2us(source_name));
        if (node_model.node_resources.end() == nmos::find_resource(node_model.node_resources, { candidate, nmos::types::source })) return {};
        return candidate;
    }

    nmos::id server::flow_id(const std::string& sender_name) const
    {
        auto lock = node_model.read_lock();
        const auto candidate = impl::make_id(nmos::experimental::fields::seed_id(node_model.settings), nmos::types::flow, utility::s2us(sender_name));
        if (node_model.node_resources.end() == nmos::find_resource(node_model.node_resources, { candidate, nmos::types::flow })) return {};
        return candidate;
    }
}

NVNMOS_API
bool create_nmos_node_server(
    const NvNmosNodeConfig* config,
    NvNmosNodeServer* server)
{
    if (!config || !server) return false;
    try
    {
        std::unique_ptr<nvnmos::server> impl(new nvnmos::server(*config, server));

        server->impl = impl.release();
        return true;
    }
    catch (...)
    {
        return false;
    }
}

NVNMOS_API
bool destroy_nmos_node_server(
    NvNmosNodeServer* server)
{
    if (!server) return false;
    auto impl = (nvnmos::server*)server->impl;
    delete impl;
    server->impl = 0;

    return true;
}

NVNMOS_API
bool add_nmos_receiver_to_node_server(
    NvNmosNodeServer* server,
    const NvNmosReceiverConfig* config)
{
    if (!server) return false;
    auto impl = (nvnmos::server*)server->impl;
    if (!impl) return false;
    if (!config) return false;

    try
    {
        impl->add_receiver(*config);
        return true;
    }
    catch (...)
    {
        return false;
    }
}

NVNMOS_API
bool remove_nmos_receiver_from_node_server(
    NvNmosNodeServer* server,
    const char* receiver_name)
{
    if (!server) return false;
    auto impl = (nvnmos::server*)server->impl;
    if (!impl) return false;
    if (!receiver_name) return false;

    try
    {
        impl->remove_receiver(receiver_name);
        return true;
    }
    catch (...)
    {
        return false;
    }
}

NVNMOS_API
bool add_nmos_sender_to_node_server(
    NvNmosNodeServer* server,
    const NvNmosSenderConfig* config)
{
    if (!server) return false;
    auto impl = (nvnmos::server*)server->impl;
    if (!impl) return false;
    if (!config) return false;

    try
    {
        impl->add_sender(*config);
        return true;
    }
    catch (...)
    {
        return false;
    }
}

NVNMOS_API
bool remove_nmos_sender_from_node_server(
    NvNmosNodeServer* server,
    const char* sender_name)
{
    if (!server) return false;
    auto impl = (nvnmos::server*)server->impl;
    if (!impl) return false;
    if (!sender_name) return false;

    try
    {
        impl->remove_sender(sender_name);
        return true;
    }
    catch (...)
    {
        return false;
    }
}

NVNMOS_API
bool add_nmos_channelmapping_to_node_server(
    NvNmosNodeServer* server,
    const char* name,
    const NvNmosChannelMappingConfig* mapping)
{
    if (!server) return false;
    auto impl = (nvnmos::server*)server->impl;
    if (!impl) return false;
    if (!name || !mapping) return false;

    try
    {
        impl->add_channelmapping(name, *mapping);
        return true;
    }
    catch (...)
    {
        return false;
    }
}

NVNMOS_API
bool remove_nmos_channelmapping_from_node_server(
    NvNmosNodeServer* server,
    const char* name)
{
    if (!server) return false;
    auto impl = (nvnmos::server*)server->impl;
    if (!impl) return false;
    if (!name) return false;

    try
    {
        impl->remove_channelmapping(name);
        return true;
    }
    catch (...)
    {
        return false;
    }
}

NVNMOS_API
bool nmos_connection_activate(
    NvNmosNodeServer* server,
    NvNmosSide side,
    const char* name,
    const char* transport_file)
{
    if (!server) return false;
    auto impl = (nvnmos::server*)server->impl;
    if (!impl) return false;
    if (!name) return false;
    if (!transport_file) transport_file = "";

    try
    {
        const auto type = nvnmos::type_from_side(side);
        impl->activate_connection(type, name, transport_file);
        return true;
    }
    catch (...)
    {
        return false;
    }
}

NVNMOS_API
bool nmos_annotation_update(
    NvNmosNodeServer* server,
    NvNmosResourceType type,
    const char* name,
    const NvNmosAnnotation* annotation)
{
    if (!server) return false;
    auto impl = (nvnmos::server*)server->impl;
    if (!impl) return false;
    if (!annotation) return false;

    try
    {
        const auto resource_type = nvnmos::type_from_resource_type(type);
        impl->update_annotation(resource_type, name ? name : "", annotation);
        return true;
    }
    catch (...)
    {
        return false;
    }
}

NVNMOS_API
bool nmos_channelmapping_activate(
    NvNmosNodeServer* server,
    const char* name,
    const char* output_id,
    const NvNmosChannelMappingActiveMapEntry* active_map,
    size_t num_active_map)
{
    if (!server) return false;
    auto impl = (nvnmos::server*)server->impl;
    if (!impl) return false;
    if (!name || !output_id) return false;

    try
    {
        impl->activate_channelmapping(name, output_id, active_map, num_active_map);
        return true;
    }
    catch (...)
    {
        return false;
    }
}

namespace nvnmos
{
    inline bool copy_id_to_buffer(const nmos::id& id, char* out, size_t out_len)
    {
        if (!out || out_len < NVNMOS_ID_LEN) return false;
        if (id.empty()) return false;
        const auto narrow = utility::us2s(id);
        if (narrow.size() + 1 > out_len) return false;
        std::memcpy(out, narrow.data(), narrow.size());
        out[narrow.size()] = '\0';
        return true;
    }
}

NVNMOS_API
bool nmos_make_id(
    const char* seed,
    NvNmosResourceType type,
    const char* name,
    char* out,
    size_t out_len)
{
    if (!seed) return false;
    try
    {
        const auto seed_id = nmos::make_repeatable_id(nvnmos::seed_namespace_id, utility::s2us(seed));
        const auto resource_type = nvnmos::type_from_resource_type(type);
        if (NVNMOS_RESOURCE_NODE == type || NVNMOS_RESOURCE_DEVICE == type)
        {
            if (name) return false;
        }
        else
        {
            if (!name) return false;
        }
        return nvnmos::copy_id_to_buffer(nvnmos::impl::make_id(seed_id, resource_type, utility::s2us(name)), out, out_len);
    }
    catch (...)
    {
        return false;
    }
}

NVNMOS_API
bool nmos_make_node_id(
    const char* seed,
    char* out,
    size_t out_len)
{
    return nmos_make_id(seed, NVNMOS_RESOURCE_NODE, 0, out, out_len);
}

NVNMOS_API
bool nmos_make_device_id(
    const char* seed,
    char* out,
    size_t out_len)
{
    return nmos_make_id(seed, NVNMOS_RESOURCE_DEVICE, 0, out, out_len);
}

NVNMOS_API
bool nmos_make_sender_id(
    const char* seed,
    const char* sender_name,
    char* out,
    size_t out_len)
{
    return nmos_make_id(seed, NVNMOS_RESOURCE_SENDER, sender_name, out, out_len);
}

NVNMOS_API
bool nmos_make_receiver_id(
    const char* seed,
    const char* receiver_name,
    char* out,
    size_t out_len)
{
    return nmos_make_id(seed, NVNMOS_RESOURCE_RECEIVER, receiver_name, out, out_len);
}

NVNMOS_API
bool nmos_make_source_id(
    const char* seed,
    const char* sender_name,
    char* out,
    size_t out_len)
{
    return nmos_make_id(seed, NVNMOS_RESOURCE_SOURCE, sender_name, out, out_len);
}

NVNMOS_API
bool nmos_make_flow_id(
    const char* seed,
    const char* sender_name,
    char* out,
    size_t out_len)
{
    return nmos_make_id(seed, NVNMOS_RESOURCE_FLOW, sender_name, out, out_len);
}

NVNMOS_API
bool nmos_get_id(
    const NvNmosNodeServer* server,
    NvNmosResourceType type,
    const char* name,
    char* out,
    size_t out_len)
{
    if (!server) return false;
    auto impl = (nvnmos::server*)server->impl;
    if (!impl) return false;
    try
    {
        if (NVNMOS_RESOURCE_NODE == type || NVNMOS_RESOURCE_DEVICE == type)
        {
            if (name) return false;
        }
        else
        {
            if (!name) return false;
        }

        const auto id = [&]() -> nmos::id
        {
            switch (type)
            {
            case NVNMOS_RESOURCE_NODE: return impl->node_id();
            case NVNMOS_RESOURCE_DEVICE: return impl->device_id();
            case NVNMOS_RESOURCE_SOURCE: return impl->source_id(name);
            case NVNMOS_RESOURCE_FLOW: return impl->flow_id(name);
            case NVNMOS_RESOURCE_SENDER: return impl->sender_id(name);
            case NVNMOS_RESOURCE_RECEIVER: return impl->receiver_id(name);
            default: return {};
            }
        }();
        return nvnmos::copy_id_to_buffer(id, out, out_len);
    }
    catch (...)
    {
        return false;
    }
}

NVNMOS_API
bool nmos_get_node_id(
    const NvNmosNodeServer* server,
    char* out,
    size_t out_len)
{
    return nmos_get_id(server, NVNMOS_RESOURCE_NODE, 0, out, out_len);
}

NVNMOS_API
bool nmos_get_device_id(
    const NvNmosNodeServer* server,
    char* out,
    size_t out_len)
{
    return nmos_get_id(server, NVNMOS_RESOURCE_DEVICE, 0, out, out_len);
}

NVNMOS_API
bool nmos_get_sender_id(
    const NvNmosNodeServer* server,
    const char* sender_name,
    char* out,
    size_t out_len)
{
    return nmos_get_id(server, NVNMOS_RESOURCE_SENDER, sender_name, out, out_len);
}

NVNMOS_API
bool nmos_get_receiver_id(
    const NvNmosNodeServer* server,
    const char* receiver_name,
    char* out,
    size_t out_len)
{
    return nmos_get_id(server, NVNMOS_RESOURCE_RECEIVER, receiver_name, out, out_len);
}

NVNMOS_API
bool nmos_get_source_id(
    const NvNmosNodeServer* server,
    const char* sender_name,
    char* out,
    size_t out_len)
{
    return nmos_get_id(server, NVNMOS_RESOURCE_SOURCE, sender_name, out, out_len);
}

NVNMOS_API
bool nmos_get_flow_id(
    const NvNmosNodeServer* server,
    const char* sender_name,
    char* out,
    size_t out_len)
{
    return nmos_get_id(server, NVNMOS_RESOURCE_FLOW, sender_name, out, out_len);
}
