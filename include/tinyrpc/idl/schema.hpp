#ifndef TINYRPC_IDL_SCHEMA_HPP
#define TINYRPC_IDL_SCHEMA_HPP

#include <cstddef>
#include <deque>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "tinyrpc/idl/descriptor.hpp"

namespace tinyrpc::idl {

class Parser;

// Owns every descriptor produced by parsing one IDL document.
//
// Descriptors, field tables and names live in node based containers so all
// pointers and string views handed out by the schema stay valid for the schema
// lifetime. The schema is therefore neither copyable nor movable.
class Schema {
public:
    Schema() = default;

    Schema(const Schema&) = delete;
    Schema& operator=(const Schema&) = delete;
    Schema(Schema&&) = delete;
    Schema& operator=(Schema&&) = delete;

    ~Schema() = default;

    void clear();

    const std::string& package() const noexcept { return package_; }

    IdlSyntax syntax() const noexcept { return syntax_; }

    std::size_t message_count() const noexcept { return messages_.size(); }

    const MessageDescriptor* message_at(std::size_t index) const noexcept {
        return index < messages_.size() ? &messages_[index] : nullptr;
    }

    const MessageDescriptor* find_message(std::string_view name) const noexcept {
        if (!name.empty() && name.front() == '.') {
            name.remove_prefix(1);
        }
        const auto it = message_index_.find(name);
        return it == message_index_.end() ? nullptr : &messages_[it->second];
    }

    std::size_t enum_count() const noexcept { return enums_.size(); }

    const EnumDescriptor* enum_at(std::size_t index) const noexcept {
        return index < enums_.size() ? &enums_[index] : nullptr;
    }

    const EnumDescriptor* find_enum(std::string_view name) const noexcept {
        if (!name.empty() && name.front() == '.') {
            name.remove_prefix(1);
        }
        const auto it = enum_index_.find(name);
        return it == enum_index_.end() ? nullptr : &enums_[it->second];
    }

    std::size_t service_count() const noexcept { return services_.size(); }

    const ServiceDescriptor* service_at(std::size_t index) const noexcept {
        return index < services_.size() ? &services_[index] : nullptr;
    }

    const ServiceDescriptor* find_service(std::string_view name) const noexcept {
        if (!name.empty() && name.front() == '.') {
            name.remove_prefix(1);
        }
        const auto it = service_index_.find(name);
        return it == service_index_.end() ? nullptr : &services_[it->second];
    }

private:
    friend class Parser;

    // Stores text in stable storage and returns a view over it.
    std::string_view intern(std::string_view text) {
        names_.emplace_back(text);
        return names_.back();
    }

    std::string package_;
    IdlSyntax syntax_ = IdlSyntax::PROTO2;
    std::deque<std::string> names_;
    std::deque<MessageDescriptor> messages_;
    std::deque<std::vector<FieldDescriptor>> field_blocks_;
    // Synthetic entry messages created for map fields (key = 1, value = 2).
    std::deque<MessageDescriptor> map_entries_;
    std::deque<std::vector<FieldDescriptor>> map_entry_field_blocks_;
    std::deque<EnumDescriptor> enums_;
    std::deque<std::vector<EnumValueDescriptor>> enum_value_blocks_;
    std::deque<ServiceDescriptor> services_;
    std::deque<std::vector<MethodDescriptor>> method_blocks_;
    // Per-message `reserved` lists, indexed in parallel with messages_.
    std::deque<std::vector<ReservedRange>> reserved_range_blocks_;
    std::deque<std::vector<std::string_view>> reserved_name_blocks_;
    // Per-message proto2 extension ranges and `extend` fields.
    std::deque<std::vector<ExtensionRange>> extension_range_blocks_;
    std::deque<std::vector<FieldDescriptor>> extension_field_blocks_;
    // Per-enum reserved lists, indexed in parallel with enums_.
    std::deque<std::vector<ReservedEnumRange>> enum_reserved_range_blocks_;
    std::deque<std::vector<std::string_view>> enum_reserved_name_blocks_;
    // Per-message oneof groups, indexed in parallel with messages_.
    std::deque<std::vector<OneofDescriptor>> oneof_descriptor_blocks_;
    std::deque<std::vector<std::uint32_t>> oneof_member_blocks_;
    std::unordered_map<std::string_view, std::size_t> message_index_;
    std::unordered_map<std::string_view, std::size_t> enum_index_;
    std::unordered_map<std::string_view, std::size_t> service_index_;
};

inline void Schema::clear() {
    package_.clear();
    syntax_ = IdlSyntax::PROTO2;
    names_.clear();
    messages_.clear();
    field_blocks_.clear();
    map_entries_.clear();
    map_entry_field_blocks_.clear();
    enums_.clear();
    enum_value_blocks_.clear();
    services_.clear();
    method_blocks_.clear();
    oneof_descriptor_blocks_.clear();
    oneof_member_blocks_.clear();
    reserved_range_blocks_.clear();
    reserved_name_blocks_.clear();
    extension_range_blocks_.clear();
    extension_field_blocks_.clear();
    enum_reserved_range_blocks_.clear();
    enum_reserved_name_blocks_.clear();
    message_index_.clear();
    enum_index_.clear();
    service_index_.clear();
}

}  // namespace tinyrpc::idl

#endif  // TINYRPC_IDL_SCHEMA_HPP
