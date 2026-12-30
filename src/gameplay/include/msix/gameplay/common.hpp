// Shared types of the gameplay services.
//
// Errors: services return msix::script::Status / Result. The message of a gameplay error
// starts with a reason code and a colon ("insufficient-funds: balance 50 is below 120"),
// so programs can branch on it; the codes are listed in reason::.
#pragma once

#include "msix/gameplay/export.hpp"
#include "msix/scripting/status.hpp"
#include "msix/scripting/value.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

namespace msix::gameplay {

using script::ErrorCode;
using script::Result;
using script::Status;
using script::Value;

/// Who owns an account, container or property: ("character", <uuid>), ("property", <id>),
/// ("system", "treasury"), or a server-defined kind ("faction", "gang-12").
struct Owner {
    std::string kind;
    std::string id;
    friend bool operator==(const Owner&, const Owner&) = default;
};

/// Wall-clock time in Unix milliseconds (injectable for tests).
using Clock = std::function<std::int64_t()>;

/// Host events raised by the services: name ("gameplay.economy.transaction") and payload.
using EventSink = std::function<void(std::string_view event, const Value& payload)>;

/// Reason codes that start gameplay error messages.
namespace reason {
inline constexpr std::string_view kInvalid = "invalid";                   ///< Malformed argument.
inline constexpr std::string_view kNotFound = "not-found";
inline constexpr std::string_view kNotOwner = "not-owner";               ///< The character does not own it / may not access it.
inline constexpr std::string_view kSlotLimit = "slot-limit";             ///< Character slots full.
inline constexpr std::string_view kNameTaken = "name-taken";
inline constexpr std::string_view kRetired = "retired";
inline constexpr std::string_view kInsufficientFunds = "insufficient-funds";
inline constexpr std::string_view kBalanceLimit = "balance-limit";       ///< Would exceed max_balance or overflow.
inline constexpr std::string_view kAmountLimit = "amount-limit";         ///< Above max_transaction, or not positive.
inline constexpr std::string_view kCapacity = "capacity";                ///< Container slots or weight.
inline constexpr std::string_view kOutOfStock = "out-of-stock";
inline constexpr std::string_view kUnavailable = "unavailable";          ///< Property not for sale/rent, offer expired...
inline constexpr std::string_view kRequestReused = "request-reused";     ///< request_key used for another operation.
inline constexpr std::string_view kUnsupported = "unsupported";          ///< Not supported by the runtime's capabilities.
inline constexpr std::string_view kDisabled = "disabled";                ///< The service is not enabled.
inline constexpr std::string_view kNoSession = "no-session";            ///< No such session, or the character is not active in one.
inline constexpr std::string_view kNoCharacter = "no-character";        ///< The session has no active character yet.
inline constexpr std::string_view kUnauthenticated = "unauthenticated";  ///< The identity provider refused the credential.
inline constexpr std::string_view kRefused = "refused";                  ///< Admission refused (ban, allowlist, maintenance, password).
inline constexpr std::string_view kFull = "full";                        ///< The server has no free session.
inline constexpr std::string_view kDuplicate = "duplicate";              ///< The account already has a session here.
inline constexpr std::string_view kInUse = "in-use";                     ///< The character is active in another session.
inline constexpr std::string_view kDead = "dead";                        ///< The character is dead (vitals): respawn it first.
inline constexpr std::string_view kAlive = "alive";                      ///< The character is alive (vitals): respawn needs force.
inline constexpr std::string_view kStale = "stale";                      ///< A reference to an earlier spawn of a vehicle.
inline constexpr std::string_view kOccupied = "occupied";                ///< The seat is taken, or the character already sits in a vehicle.
inline constexpr std::string_view kLocked = "locked";                    ///< The vehicle is locked and the character has no key.
inline constexpr std::string_view kTooFast = "too-fast";                 ///< A driven vehicle would have moved faster than its model allows.
inline constexpr std::string_view kConflict = "conflict";                ///< Appearance items that cannot be worn together.
inline constexpr std::string_view kRestricted = "restricted";            ///< An item the character holds no entitlement for.
} // namespace reason

/// Builds an error whose message starts with the reason code.
inline Status failure(ErrorCode code, std::string_view why, std::string_view message) {
    return {code, std::string(why) + ": " + std::string(message)};
}

/// The reason code of a gameplay error ("" for other errors).
[[nodiscard]] inline std::string_view reason_of(const Status& st) {
    const std::string& m = st.message();
    const auto colon = m.find(':');
    if (colon == std::string::npos || colon == 0 || colon > 24) return {};
    for (std::size_t i = 0; i < colon; ++i)
        if (!((m[i] >= 'a' && m[i] <= 'z') || m[i] == '-')) return {};
    return std::string_view(m).substr(0, colon);
}

} // namespace msix::gameplay
