// Global accounts and the identity provider that authenticates them.
#pragma once

#include "msix/data/persistence.hpp"
#include "msix/gameplay/common.hpp"

#include <optional>
#include <string>

namespace msix::gameplay {

/// An identity already authenticated by a provider. `id()` is "provider:subject", the
/// same identity format as msix_server ("sixm:5f2c...", "synthetic:alice").
struct AuthenticatedIdentity {
    std::string provider;       ///< 1-16 of a-z, 0-9, '-'
    std::string subject;        ///< 1-64 of letters, digits, '.', '_', '-', '@'
    std::string display_name;   ///< Shown to people; not unique; at most 64 characters
    [[nodiscard]] std::string id() const { return provider + ":" + subject; }
};

/// Turns a credential presented by a client (a session token, a signed ticket) into an
/// authenticated identity. The production SixM account service will be one
/// implementation; this assignment provides only the synthetic one below.
class IAccountIdentityProvider {
public:
    virtual ~IAccountIdentityProvider() = default;
    [[nodiscard]] virtual std::string_view name() const = 0;
    virtual Result<AuthenticatedIdentity> authenticate(std::string_view credential) = 0;
};

/// For tests and development only: accepts "synthetic:<subject>" and authenticates it
/// without any proof. It refuses everything unless constructed with enabled = true, so a
/// production configuration cannot use it by accident.
class SyntheticIdentityProvider final : public IAccountIdentityProvider {
public:
    explicit SyntheticIdentityProvider(bool enabled) : enabled_(enabled) {}
    [[nodiscard]] std::string_view name() const override { return "synthetic"; }
    MSIX_GAMEPLAY_API Result<AuthenticatedIdentity> authenticate(std::string_view credential) override;

private:
    bool enabled_;
};

[[nodiscard]] MSIX_GAMEPLAY_API bool valid_identity(std::string_view identity) noexcept;

struct Account {
    std::string id;             ///< UUID
    std::string identity;       ///< "provider:subject"
    std::string display_name;
    std::int64_t created_at = 0, last_seen_at = 0;  ///< Unix ms
};

class AccountService {
public:
    AccountService(data::Database& db, Clock clock) : db_(db), clock_(std::move(clock)) {}
    /// Finds the account of an authenticated identity, creating it on first sight, and
    /// records the visit.
    MSIX_GAMEPLAY_API Result<Account> resolve(const AuthenticatedIdentity& identity);
    MSIX_GAMEPLAY_API Result<Account> get(std::string_view account_id);
    MSIX_GAMEPLAY_API Result<std::optional<Account>> find(std::string_view identity);

private:
    data::Database& db_;
    Clock clock_;
};

} // namespace msix::gameplay
