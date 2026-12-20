#pragma once

#include <cstdint>
#include <string>

namespace neodesk::core {

using NodeId = std::string;
using SessionId = std::string;
using ParticipantId = std::string;

enum class Role {
  Host,
  Controller,
  Viewer,
  Agent,
};

enum class Capability : std::uint32_t {
  View = 1u << 0,
  Audio = 1u << 1,
  Annotate = 1u << 2,
  Control = 1u << 3,
  FileTransfer = 1u << 4,
  AgentExecute = 1u << 5,
};

class CapabilitySet {
 public:
  constexpr CapabilitySet() noexcept = default;
  explicit constexpr CapabilitySet(std::uint32_t mask) noexcept : mask_(mask) {}

  static constexpr CapabilitySet Of(Capability capability) noexcept {
    return CapabilitySet(static_cast<std::uint32_t>(capability));
  }

  constexpr bool Has(Capability capability) const noexcept {
    return (mask_ & static_cast<std::uint32_t>(capability)) != 0;
  }

  constexpr bool ContainsAll(const CapabilitySet& other) const noexcept {
    return (mask_ & other.mask_) == other.mask_;
  }

  CapabilitySet& Add(Capability capability) noexcept {
    mask_ |= static_cast<std::uint32_t>(capability);
    return *this;
  }

  CapabilitySet& Remove(Capability capability) noexcept {
    mask_ &= ~static_cast<std::uint32_t>(capability);
    return *this;
  }

  constexpr bool Empty() const noexcept { return mask_ == 0; }
  constexpr std::uint32_t Value() const noexcept { return mask_; }

  friend constexpr bool operator==(const CapabilitySet&,
                                   const CapabilitySet&) = default;

 private:
  std::uint32_t mask_ = 0;
};

struct Participant {
  ParticipantId id;
  std::string display_name;
  Role role = Role::Viewer;
  CapabilitySet capabilities;
  bool connected = true;
};

inline bool HasCapability(const Participant& participant,
                          Capability capability) noexcept {
  return participant.capabilities.Has(capability);
}

}  // namespace neodesk::core
