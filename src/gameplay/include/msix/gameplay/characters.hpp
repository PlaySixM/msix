// Characters: server-specific identities of an account, with appearance, outfits,
// attributes and namespaced gameplay data.
#pragma once

#include "msix/data/persistence.hpp"
#include "msix/gameplay/common.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace msix::gameplay {

// ---- appearance ---------------------------------------------------------------------------------

/// Current appearance schema version (documents carry "schema": 1).
inline constexpr int kAppearanceSchema = 1;

/// Limits of one clothing or accessory slot: drawable 0..max_drawable, texture 0..max_texture.
struct ComponentSlot {
    std::int64_t max_drawable = 0;
    std::int64_t max_texture = 0;
};

/// What a runtime adapter can present. Published by the adapter (or the server owner for
/// it); an appearance using anything not listed here is rejected ("unsupported"). A count
/// of 0 means the feature is not supported at all.
struct AppearanceCapabilities {
    std::set<std::string> archetypes;                 ///< Base characters, e.g. "male", "female", "custom.robot"
    std::int64_t skin_tones = 0;                      ///< skin_tone in 0..skin_tones-1
    std::int64_t eye_colors = 0;
    std::int64_t hair_styles = 0, hair_colors = 0;
    std::int64_t facial_hair_styles = 0;              ///< facial hair colours use hair_colors
    std::int64_t face_shapes = 0;                     ///< face.shape.mother / father in 0..face_shapes-1
    std::set<std::string> face_morphs;                ///< names allowed in face.morphs (values -1..1)
    std::set<std::string> body_parameters;            ///< names allowed in body (values -1..1)
    std::map<std::string, ComponentSlot> clothing;    ///< slot name -> limits
    std::map<std::string, ComponentSlot> accessories;
    std::set<std::string> tattoo_zones;
    std::size_t max_tattoos = 0;
    std::set<std::string> extensions;                 ///< namespaces allowed in "extensions"

    /// Reads capabilities from a Value (as parsed from the adapter's JSON or TOML):
    /// {"archetypes":[...], "skin_tones":46, "clothing":{"torso":{"max_drawable":200,"max_texture":15}}, ...}
    [[nodiscard]] MSIX_GAMEPLAY_API static Result<AppearanceCapabilities> from_value(const Value& v);
    [[nodiscard]] MSIX_GAMEPLAY_API Value to_value() const;
};

/// Validates an appearance document (schema, then capabilities). The error message names
/// the field: "unsupported: /hair/style 40 is outside 0..31".
[[nodiscard]] MSIX_GAMEPLAY_API Status validate_appearance(const Value& appearance, const AppearanceCapabilities& caps);
/// Validates an outfit: {"clothing":[...], "accessories":[...]} with the same rules.
[[nodiscard]] MSIX_GAMEPLAY_API Status validate_outfit(const Value& outfit, const AppearanceCapabilities& caps);

// ---- characters ---------------------------------------------------------------------------------

/// A server-defined attribute (health, xp, level, reputation...).
struct AttributeDefinition {
    std::string name;                  ///< 1-32 of a-z, 0-9, '_'
    enum class Type : std::uint8_t { Integer, Number, Boolean, Text } type = Type::Integer;
    std::int64_t min = INT64_MIN, max = INT64_MAX;  ///< Integer bounds
    Value initial;                     ///< Default for new characters (must fit the type)
};

struct CharacterConfig {
    std::string server_id = "default";           ///< Characters belong to one server
    std::uint32_t max_characters_per_account = 3;
    std::size_t name_min = 3, name_max = 24;     ///< Name length in bytes (UTF-8)
    std::vector<std::string> reserved_names;     ///< Case-insensitive
    std::size_t max_metadata_bytes = 16 * 1024;  ///< JSON size of metadata
    std::size_t max_data_bytes = 64 * 1024;      ///< JSON size of one data value
    std::size_t max_data_keys = 256;             ///< Keys per character and namespace
    std::uint32_t max_outfits = 20;
    std::vector<AttributeDefinition> attributes;
};

struct Character {
    std::string id;                  ///< UUID
    std::string account_id;
    std::string server_id;
    std::string name;
    std::string state;               ///< "active" or "retired"
    Value appearance;                ///< Validated appearance document
    Value metadata;                  ///< Free-form map (server-defined)
    std::int64_t created_at = 0, last_played_at = 0, retired_at = 0;
    std::int64_t play_time_ms = 0;   ///< Accrued by the session coordinator
    std::int64_t appearance_revision = 0; ///< Grows by one with every appearance change (C011)
};

/// Public information about a character (lookup results).
struct CharacterSummary {
    std::string id;
    std::string name;
};

struct Outfit {
    std::string name;
    Value outfit;                    ///< {"clothing":[...], "accessories":[...]}
    std::int64_t created_at = 0;
};

class AppearanceCatalogue;

/// Options of CharacterService::write_appearance.
struct AppearanceWrite {
    std::optional<std::int64_t> expected_revision;  ///< Refuse (stale) unless the stored revision is this
    bool skip_guard = false;                        ///< Do not run the appearance guard (forced writes)
};

/// Called before an appearance is stored (set, outfit applied); an error refuses the change.
/// `before` is nil for a new character. Runs inside the write transaction.
using AppearanceGuard = std::function<Status(data::Transaction& tx, std::string_view character_id, const Value& before, const Value& after)>;

class CharacterService {
public:
    MSIX_GAMEPLAY_API CharacterService(data::Database& db, CharacterConfig config, AppearanceCapabilities caps, Clock clock, EventSink events);

    // Lifecycle
    [[nodiscard]] MSIX_GAMEPLAY_API Result<std::vector<Character>> list(std::string_view account_id, bool include_retired = false);
    /// Creates a character. Fails with slot-limit, name-taken, invalid (name, metadata) or
    /// unsupported (appearance).
    MSIX_GAMEPLAY_API Result<Character> create(std::string_view account_id, std::string_view name, const Value& appearance,
                                               const Value& metadata = Value(Value::Map{}));
    [[nodiscard]] MSIX_GAMEPLAY_API Result<Character> get(std::string_view character_id);
    /// Chooses a character to play: it must belong to the account and be active. Records
    /// the time and raises gameplay.character.selected.
    MSIX_GAMEPLAY_API Result<Character> select(std::string_view account_id, std::string_view character_id);
    /// Retires (soft-deletes) a character: its name becomes free, its history stays.
    MSIX_GAMEPLAY_API Status retire(std::string_view account_id, std::string_view character_id);
    /// Active characters of this server whose name equals `query` or starts with it
    /// (ASCII case ignored; at least 2 bytes), ordered by name; at most `limit` (1-20).
    /// Returns only ids and names.
    [[nodiscard]] MSIX_GAMEPLAY_API Result<std::vector<CharacterSummary>> find(std::string_view query, std::size_t limit = 10);

    // Appearance, metadata, outfits
    MSIX_GAMEPLAY_API Status set_appearance(std::string_view character_id, const Value& appearance);
    /// Stores an appearance (schema 1 or 2, validated) and returns the new revision.
    MSIX_GAMEPLAY_API Result<std::int64_t> write_appearance(std::string_view character_id, const Value& appearance, AppearanceWrite options = {});
    /// Validates a document by its schema: 1 against the capabilities, 2 against the catalogue.
    [[nodiscard]] MSIX_GAMEPLAY_API Status validate(const Value& appearance) const;
    [[nodiscard]] MSIX_GAMEPLAY_API Status validate_outfit_any(const Value& outfit) const;
    MSIX_GAMEPLAY_API Status set_metadata(std::string_view character_id, const Value& metadata);
    MSIX_GAMEPLAY_API Status save_outfit(std::string_view character_id, std::string_view name, const Value& outfit);
    [[nodiscard]] MSIX_GAMEPLAY_API Result<std::vector<Outfit>> outfits(std::string_view character_id);
    /// Replaces the appearance's clothing and accessories with the outfit's.
    MSIX_GAMEPLAY_API Result<Value> apply_outfit(std::string_view character_id, std::string_view name);
    MSIX_GAMEPLAY_API Status delete_outfit(std::string_view character_id, std::string_view name);

    // Attributes (server-defined, typed)
    [[nodiscard]] MSIX_GAMEPLAY_API Result<Value> attributes(std::string_view character_id);
    MSIX_GAMEPLAY_API Status set_attribute(std::string_view character_id, std::string_view name, const Value& value);
    /// Adds to an integer attribute atomically (overflow and bounds checked); returns the new value.
    MSIX_GAMEPLAY_API Result<std::int64_t> add_attribute(std::string_view character_id, std::string_view name, std::int64_t delta);

    // Namespaced data: each resource (or subsystem) has its own namespace.
    MSIX_GAMEPLAY_API Status set_data(std::string_view character_id, std::string_view ns, std::string_view key, const Value& value);
    [[nodiscard]] MSIX_GAMEPLAY_API Result<Value> get_data(std::string_view character_id, std::string_view ns, std::string_view key);
    MSIX_GAMEPLAY_API Status delete_data(std::string_view character_id, std::string_view ns, std::string_view key);
    [[nodiscard]] MSIX_GAMEPLAY_API Result<std::vector<std::string>> data_keys(std::string_view character_id, std::string_view ns);

    /// Runs inside the transaction that creates a character (GameplayServices uses it for
    /// starting cash). An error cancels the creation.
    void set_create_hook(std::function<Status(data::Transaction&, const Character&)> hook) { create_hook_ = std::move(hook); }

    /// Schema 2 support (C011). Set before serving; null refuses schema 2 documents.
    void set_appearance_catalogue(std::shared_ptr<const AppearanceCatalogue> catalogue) { catalogue_ = std::move(catalogue); }
    [[nodiscard]] const std::shared_ptr<const AppearanceCatalogue>& appearance_catalogue() const { return catalogue_; }
    /// Runs before every appearance write unless AppearanceWrite::skip_guard (AppearanceService
    /// checks restricted items with it). Set before serving.
    void set_appearance_guard(AppearanceGuard guard) { guard_ = std::move(guard); }
    [[nodiscard]] const AppearanceCapabilities& capabilities() const { return caps_; }
    [[nodiscard]] const CharacterConfig& config() const { return cfg_; }

private:
    data::Database& db_;
    CharacterConfig cfg_;
    AppearanceCapabilities caps_;
    Clock clock_;
    EventSink events_;
    std::function<Status(data::Transaction&, const Character&)> create_hook_;
    std::shared_ptr<const AppearanceCatalogue> catalogue_;
    AppearanceGuard guard_;
};

/// True for an active character of `account_id` (used by other services' ownership checks).
[[nodiscard]] MSIX_GAMEPLAY_API Result<bool> character_active(data::Transaction& tx, std::string_view character_id);

} // namespace msix::gameplay
