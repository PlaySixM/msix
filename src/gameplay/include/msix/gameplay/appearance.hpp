// Character appearance, schema 2 (C011): a model catalogue the runtime publishes, documents
// validated against it, outfits, restricted items, previews and revisions for change-based
// synchronisation.
//
// Appearance is data. The server stores and validates it; drawing it on a game character
// is the job of an authorised runtime adapter that reads the same catalogue. Every model,
// parameter and item states how far it is qualified on a real runtime (Support), so a
// catalogue written for tests is never mistaken for verified 3D customisation.
//
// Schema 1 documents (characters.hpp, AppearanceCapabilities) stay valid: CharacterService
// validates each document by its "schema" field, and AppearanceCatalogue::migrate_v1 turns
// a schema 1 document into a schema 2 one where the catalogue says how.
//
// Guide: docs/gameplay/APPEARANCE.md. Machine-readable: docs/gameplay/appearance.json,
// schemas/appearance.v2.schema.json, schemas/appearance-catalogue.v1.schema.json.
#pragma once

#include "msix/data/persistence.hpp"
#include "msix/gameplay/characters.hpp"
#include "msix/gameplay/common.hpp"

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace msix::gameplay {

inline constexpr int kAppearanceSchemaV2 = 2;
inline constexpr int kAppearanceCatalogueSchema = 1;

/// How far a catalogue entry is qualified on a real runtime.
enum class Support : std::uint8_t {
    Planned,       ///< Declared for the future; documents using it are refused (unsupported)
    Synthetic,     ///< Data only: tests and development, no runtime draws it
    Experimental,  ///< A runtime adapter implements it; not yet verified live
    Verified,      ///< Verified live on the runtime that published the catalogue
};
[[nodiscard]] MSIX_GAMEPLAY_API std::string_view to_string(Support s) noexcept;

/// A visual parameter: a number in a range (morphs, proportions), an index (style, shape)
/// or a colour (index into a palette).
struct ParameterDef {
    std::string id;     ///< "face.jaw_width", "hair.color": groups separated by '.'
    std::string group;  ///< The part before the first '.' unless given
    std::string label;
    enum class Kind : std::uint8_t { Scalar, Index, Color } kind = Kind::Scalar;
    double min = -1.0, max = 1.0;  ///< Scalar range
    std::int64_t count = 0;        ///< Index: 0..count-1; colour: the palette's size
    std::string palette;           ///< Colour parameters
    Value default_value;           ///< Number (scalar) or integer (index, colour)
    Support support = Support::Synthetic;
};

/// Where items are worn. A slot takes one item, or up to max_items (tattoos, jewellery).
struct SlotDef {
    std::string id;     ///< "top", "hair", "tattoo.torso"
    std::string group;  ///< "clothing", "hair", "accessory", "tattoo", ...
    std::string label;
    bool required = false;     ///< Must hold an item after presets and defaults
    bool outfit = true;        ///< Part of an outfit (replaced when one is applied)
    std::size_t max_items = 1; ///< 1-16
};

struct ItemDef {
    std::string id;     ///< "top.denim_jacket"
    std::string slot;
    std::string label;
    std::set<std::string> models;              ///< Empty: every model with the slot
    std::vector<std::string> variants;         ///< Material/colour variations; empty: none
    std::vector<std::string> tint_palettes;    ///< 0-3 tint channels, each a palette
    std::set<std::string> tags;                ///< Free classification ("police", "formal")
    std::set<std::string> required;            ///< "requires": entitlements, any of which allows wearing it
    std::set<std::string> conflicts;           ///< Item ids, or "slot:<id>", it cannot be worn with
    std::set<std::string> covers;              ///< Slots it hides (visual hint, not a conflict)
    Support support = Support::Synthetic;
    Value raw;                                 ///< The entry as written (labels, prices, runtime data)
};

struct PresetDef {
    std::string id, label;
    Value items;  ///< {slot: selection}
    Value raw;
};

/// Roleplay data stored with the appearance but never drawn (and never sent to other
/// players): age, height in cm, nationality... Visual height or age belongs in parameters.
struct TraitDef {
    std::string id, label;
    enum class Type : std::uint8_t { Integer, Number, Boolean, Text, Choice } type = Type::Text;
    double min = -1e15, max = 1e15;          ///< Integer and number
    std::size_t max_length = 64;              ///< Text
    std::vector<std::string> choices;         ///< Choice
};

struct ModelDef {
    std::string id, label, archetype;
    Support support = Support::Synthetic;
    std::map<std::string, ParameterDef> parameters;  ///< Effective definitions for this model
    std::vector<std::string> slots;
    Value default_items;                             ///< {slot: selection}
    std::map<std::string, PresetDef> presets;
    std::vector<std::string> cameras, lighting;      ///< Preview views the runtime offers
    bool rotation = false;                           ///< The preview can turn the character
    Value raw;
};

/// The catalogue a runtime adapter (or the operator, for it) publishes. Immutable once read.
class AppearanceCatalogue {
public:
    /// Reads a catalogue (schemas/appearance-catalogue.v1.schema.json). Unknown keys, unknown
    /// references and out-of-range values are errors (invalid: /path ...).
    [[nodiscard]] MSIX_GAMEPLAY_API static Result<std::shared_ptr<const AppearanceCatalogue>> from_value(const Value& v);

    [[nodiscard]] const Value& to_value() const { return raw_; }
    /// Hex digest of the catalogue text; clients compare it with their own copy.
    [[nodiscard]] const std::string& etag() const { return etag_; }
    [[nodiscard]] const std::string& runtime() const { return runtime_; }
    [[nodiscard]] const std::map<std::string, ModelDef>& models() const { return models_; }
    [[nodiscard]] const std::map<std::string, SlotDef>& slots() const { return slots_; }
    [[nodiscard]] const std::map<std::string, ItemDef>& items() const { return items_; }
    [[nodiscard]] const std::map<std::string, TraitDef>& traits() const { return traits_; }
    [[nodiscard]] MSIX_GAMEPLAY_API const ModelDef* model(std::string_view id) const;
    [[nodiscard]] MSIX_GAMEPLAY_API const ItemDef* item(std::string_view id) const;
    [[nodiscard]] MSIX_GAMEPLAY_API std::int64_t palette_size(std::string_view id) const;

    /// Checks a schema 2 document: structure (invalid), then the catalogue (unsupported),
    /// then combinations (conflict). Errors name the field: "unsupported: /items/top ...".
    [[nodiscard]] MSIX_GAMEPLAY_API Status validate(const Value& appearance) const;
    /// Checks an outfit: {schema = 2, model, preset?, items}; items only in outfit slots.
    [[nodiscard]] MSIX_GAMEPLAY_API Status validate_outfit(const Value& outfit) const;
    /// The complete document: every parameter of the model (defaults filled in), every slot's
    /// items after the model defaults, the preset and the document's own choices, each item
    /// as {item, variant, tints}, plus "hidden" (slots covered by other items). Validates first.
    [[nodiscard]] MSIX_GAMEPLAY_API Result<Value> resolve(const Value& appearance) const;
    /// What other players need: a resolved document without traits.
    [[nodiscard]] MSIX_GAMEPLAY_API static Value visual(const Value& resolved);
    /// The model's default document: {schema = 2, model} (everything else from defaults).
    [[nodiscard]] MSIX_GAMEPLAY_API Result<Value> default_appearance(std::string_view model) const;
    /// Applies a patch: {model?, preset? (string or false), parameters? {id = value|false},
    /// items? {slot = selection|false}, traits? {id = value|false}}. In parameters and traits
    /// false removes the value (back to the default; a boolean trait stores false); in items false leaves the slot empty
    /// (over presets and defaults). Changing the model drops parameters and items the new
    /// model does not have. The result is not validated.
    [[nodiscard]] MSIX_GAMEPLAY_API Result<Value> apply_patch(const Value& appearance, const Value& patch) const;
    /// The appearance with the outfit's preset and items in place of those of every outfit
    /// slot. Non-outfit slots keep what is worn (written out). The outfit's model must be the
    /// appearance's.
    [[nodiscard]] MSIX_GAMEPLAY_API Result<Value> merge_outfit(const Value& appearance, const Value& outfit) const;
    /// The outfit part of an appearance (for "save what I wear").
    [[nodiscard]] MSIX_GAMEPLAY_API Result<Value> outfit_of(const Value& appearance) const;
    /// Turns a schema 1 document into schema 2: the model is the first model (by id) with
    /// the archetype; skin_tone, eye_color, hair and facial hair map to parameters named in
    /// the model's "legacy" table; clothing maps through items' "legacy" {slot, drawable,
    /// texture}. Anything the catalogue cannot map is reported in "dropped".
    /// Returns {appearance, dropped = [paths]}.
    [[nodiscard]] MSIX_GAMEPLAY_API Result<Value> migrate_v1(const Value& v1) const;

    /// Lua-facing descriptions (labels, ranges, defaults, support levels).
    [[nodiscard]] MSIX_GAMEPLAY_API Value describe_models() const;
    [[nodiscard]] MSIX_GAMEPLAY_API Result<Value> describe_model(std::string_view id) const;
    [[nodiscard]] MSIX_GAMEPLAY_API Value describe_item(const ItemDef& item) const;

private:
    AppearanceCatalogue() = default;
    Value raw_;
    std::string etag_, runtime_;
    std::map<std::string, ModelDef> models_;
    std::map<std::string, SlotDef> slots_;
    std::map<std::string, ItemDef> items_;
    std::map<std::string, std::int64_t> palettes_;
    std::map<std::string, TraitDef> traits_;
};

struct AppearanceConfig {
    std::size_t max_previews = 256;                ///< Open previews on the server
    std::int64_t preview_idle_ms = 10 * 60 * 1000; ///< A preview untouched this long ends ("expired")
    std::size_t max_entitlements = 256;            ///< Per character
};

/// A character's stored appearance.
struct AppearanceRecord {
    std::string character_id;
    std::int64_t revision = 0;  ///< Grows by one with every change (0: never written)
    int schema = 0;
    Value appearance;           ///< As stored
    Value resolved;             ///< Schema 2: resolve(appearance); schema 1: the document itself
    std::string problem;        ///< Set when the stored document no longer validates (resolved is nil)
};

/// A temporary appearance shown to one client while it edits. It changes nothing stored
/// until it is committed; cancelling it restores what the character wore.
struct Preview {
    std::string id;
    std::string owner;            ///< Who sees it (a session id in SixM)
    std::string character_id;     ///< Empty: a draft for a character not created yet
    std::int64_t base_revision = 0;
    Value appearance;             ///< The edited document (schema 2)
    Value resolved;               ///< resolve(appearance)
    Value view;                   ///< {camera, heading, lighting}
    std::int64_t version = 1;     ///< Grows with every change of the document or view
    std::int64_t started_at = 0, touched_at = 0;
};

/// Writes appearances through CharacterService (its storage, outfits and revisions) and adds
/// the schema 2 catalogue, entitlements for restricted items, previews and events.
class AppearanceService {
public:
    /// Installs the catalogue and the restricted-item check on `characters` (they outlive
    /// this service only while it exists: the destructor removes the check) and runs the
    /// migration of module "gameplay.appearance". `catalogue` may be null: schema 2 is then
    /// refused (unsupported) and only entitlements work.
    [[nodiscard]] MSIX_GAMEPLAY_API static Result<std::unique_ptr<AppearanceService>> create(
        data::Database& db, CharacterService& characters, std::shared_ptr<const AppearanceCatalogue> catalogue,
        AppearanceConfig config = {}, Clock clock = {}, EventSink events = {});
    MSIX_GAMEPLAY_API ~AppearanceService();
    AppearanceService(const AppearanceService&) = delete;
    AppearanceService& operator=(const AppearanceService&) = delete;

    [[nodiscard]] const std::shared_ptr<const AppearanceCatalogue>& catalogue() const { return catalogue_; }
    MSIX_GAMEPLAY_API void set_event_sink(EventSink sink);

    [[nodiscard]] MSIX_GAMEPLAY_API Result<AppearanceRecord> get(std::string_view character_id);
    /// Replaces the appearance. `expected_revision` refuses the write (stale) when someone
    /// changed it since. Items whose "requires" the character holds no entitlement for are
    /// refused (not-owner) unless `force`; items it already wore stay allowed.
    MSIX_GAMEPLAY_API Result<AppearanceRecord> set(std::string_view character_id, const Value& appearance,
                                                   std::optional<std::int64_t> expected_revision = {}, bool force = false);
    /// Applies a patch (AppearanceCatalogue::apply_patch) to the stored schema 2 document.
    MSIX_GAMEPLAY_API Result<AppearanceRecord> update(std::string_view character_id, const Value& patch,
                                                      std::optional<std::int64_t> expected_revision = {}, bool force = false);
    /// Saves what the character wears as a named outfit.
    MSIX_GAMEPLAY_API Status save_current_outfit(std::string_view character_id, std::string_view name);
    /// Puts an outfit document on without saving it ({schema = 2, model, preset?, items}): every
    /// outfit slot is replaced, as with a saved outfit. Uniforms, costumes, store "try on".
    MSIX_GAMEPLAY_API Result<AppearanceRecord> wear_outfit(std::string_view character_id, const Value& outfit,
                                                           std::optional<std::int64_t> expected_revision = {}, bool force = false);
    /// Applies a saved outfit (schema 1 or 2) with the same checks as set().
    MSIX_GAMEPLAY_API Result<AppearanceRecord> apply_outfit(std::string_view character_id, std::string_view name,
                                                            std::optional<std::int64_t> expected_revision = {}, bool force = false);

    // Entitlements: tags that allow restricted items (item "requires").
    [[nodiscard]] MSIX_GAMEPLAY_API Result<std::vector<std::string>> entitlements(std::string_view character_id);
    MSIX_GAMEPLAY_API Status grant(std::string_view character_id, std::string_view tag, std::string_view granted_by);
    MSIX_GAMEPLAY_API Status revoke(std::string_view character_id, std::string_view tag);
    /// Whether the character may wear the item now (entitlement, model).
    [[nodiscard]] MSIX_GAMEPLAY_API Result<bool> may_wear(std::string_view character_id, std::string_view item_id);

    // Previews
    /// Starts a preview for `owner`, ending the owner's previous one ("replaced"). Several owners
    /// may preview one character; a commit is refused (stale) if the character changed since. The base is the character's appearance, or `base` (a
    /// document or nothing: the model's default; drafts need one of the two).
    MSIX_GAMEPLAY_API Result<Preview> begin_preview(std::string_view owner, std::string_view character_id, const Value& base = {});
    /// Applies a patch, or replaces the document when `replace`. Invalid documents are refused
    /// and the preview keeps its last valid state.
    MSIX_GAMEPLAY_API Result<Preview> update_preview(std::string_view preview_id, const Value& change, bool replace = false);
    /// {camera?, heading?, lighting?} checked against the model's preview capabilities.
    MSIX_GAMEPLAY_API Result<Preview> set_preview_view(std::string_view preview_id, const Value& view);
    [[nodiscard]] MSIX_GAMEPLAY_API Result<Preview> preview(std::string_view preview_id) const;
    [[nodiscard]] MSIX_GAMEPLAY_API std::optional<Preview> preview_of_owner(std::string_view owner) const;
    /// Stores the preview as the character's appearance (stale if the stored revision moved
    /// since the preview began) and ends it ("committed").
    MSIX_GAMEPLAY_API Result<AppearanceRecord> commit_preview(std::string_view preview_id, bool force = false);
    /// Ends it without storing anything ("cancelled" or the given reason).
    MSIX_GAMEPLAY_API Status end_preview(std::string_view preview_id, std::string_view reason = "cancelled");
    /// Ends the owner's preview (reason "owner-left"). Hosts call it on disconnect.
    MSIX_GAMEPLAY_API void forget_owner(std::string_view owner);
    /// Ends previews idle longer than preview_idle_ms ("expired"). Call from the host loop.
    MSIX_GAMEPLAY_API void update();

private:
    AppearanceService(data::Database& db, CharacterService& characters, std::shared_ptr<const AppearanceCatalogue> catalogue,
                      AppearanceConfig config, Clock clock, EventSink events);
    Status guard(data::Transaction& tx, std::string_view character_id, const Value& before, const Value& after);
    Result<AppearanceRecord> record(std::string_view character_id, std::int64_t revision, const Value& appearance) const;
    Result<AppearanceRecord> write(std::string_view character_id, const Value& appearance, std::optional<std::int64_t> expected, bool force);
    void emit(std::string_view event, const Value& payload);
    void end_locked(std::map<std::string, Preview>::iterator it, std::string_view reason, std::vector<std::pair<std::string, Value>>& out);

    data::Database& db_;
    CharacterService& characters_;
    std::shared_ptr<const AppearanceCatalogue> catalogue_;
    AppearanceConfig cfg_;
    Clock clock_;
    EventSink events_;
    mutable std::mutex mutex_;  ///< Previews
    std::map<std::string, Preview> previews_;
};

[[nodiscard]] MSIX_GAMEPLAY_API Value to_value(const AppearanceRecord& r);
[[nodiscard]] MSIX_GAMEPLAY_API Value to_value(const Preview& p);

} // namespace msix::gameplay
