#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace vise_menu::stash_bags {

// GTA VI 1.0.2.1 stash-bag items. The game keeps at most two under the player's
// bag holder; the three hashes are the container variants its own saves use
// (NotHGM/save-garage: TRUNK_BAGS). They are ordinary inventory items whose
// children are the goods a robbery puts in the bag.
inline constexpr std::uint32_t kItemNarcotics = 0x8C703474u; // Narcotics Stash Bag
inline constexpr std::uint32_t kItemJewelryA  = 0x970D49AEu; // Jewelry Stash Bag (A)
inline constexpr std::uint32_t kItemJewelryB  = 0x0F8B3AA4u; // Jewelry Stash Bag (B), also used for marked bills

// Inventory tree around a carried bag (verified against vise_trailer's in-game
// implementation and the vehicle_storage bag module).
inline constexpr std::uint32_t kHolderItemHash = 0xADD53A2Du; // the bag holder under HOLDER
inline constexpr std::uint32_t kContentSlotHash = 0xE2F17C38u; // GOODS: the loot inside a bag
inline constexpr std::uint32_t kHolderSlotHash = 0x5E21B84Fu; // HOLDER
inline constexpr std::uint32_t kCarrySlotHashes[2] = {0x2A0DE6F6u, 0x42ED18B0u};
inline constexpr std::uint32_t kAttachSlotHashes[2] = {0x831E3BE5u, 0xC9843C43u};

inline constexpr std::size_t kMaxCarriedBags = 2u;

struct StashBagPreset {
    std::uint32_t item_hash;
    const char* label;
    const char* description;
    const char* short_label;
};

inline constexpr std::array<StashBagPreset, 3> kPresets{{
    {kItemNarcotics, "Narcotics Stash Bag",
     "Give the game's narcotics stash-bag container (item 0x8C703474).", "Narcotics"},
    {kItemJewelryA, "Jewelry Stash Bag (A)",
     "Give jewelry stash-bag variant A (item 0x970D49AE).", "Jewelry A"},
    {kItemJewelryB, "Jewelry Stash Bag (B)",
     "Give jewelry stash-bag variant B (item 0x0F8B3AA4), the one marked bills use.", "Jewelry B"},
}};

[[nodiscard]] constexpr bool is_stash_bag_item(std::uint32_t item_hash) noexcept {
    for (const auto& preset : kPresets) {
        if (preset.item_hash == item_hash) {
            return true;
        }
    }
    return false;
}

// How many bags a grant should add when the character already carries `held`
// bags and the menu asked for `requested` (1 or 2). The game has two holder
// slots, so a grant never pushes the character past that.
[[nodiscard]] constexpr int grant_count(int requested, int held) noexcept {
    if (requested <= 0 || held < 0 || held >= static_cast<int>(kMaxCarriedBags)) {
        return 0;
    }
    const int room = static_cast<int>(kMaxCarriedBags) - held;
    return requested < room ? requested : room;
}

// Keeps the menu's display honest when an inventory query reports more items
// than a character can carry (for example a stale or duplicated save).
[[nodiscard]] constexpr int carried_count_from_quantities(int narcotics,
                                                          int jewelry_a,
                                                          int jewelry_b) noexcept {
    const int total = (narcotics > 0 ? narcotics : 0) +
                      (jewelry_a > 0 ? jewelry_a : 0) +
                      (jewelry_b > 0 ? jewelry_b : 0);
    return total < static_cast<int>(kMaxCarriedBags) ? total : static_cast<int>(kMaxCarriedBags);
}

} // namespace vise_menu::stash_bags
