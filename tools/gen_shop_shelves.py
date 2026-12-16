#!/usr/bin/env python3
"""Build per-terminal offline shelves from UEX items_prices_all (no unpacked Inv_*.json).

Every row with a game GUID (item_uuid) and a positive buy price is kept -- there is no
per-shop cap.  The UEX table is community-sourced live data; if a terminal has 504 usable
rows, the shelf gets 504 rows.

Output (both are plain text so the C++ side needs no JSON parser of its own):

  data/shop_shelves.txt   ID <id_terminal> <count> <terminal_name>\n {"Inventory":[...]}\n ...
  data/shop_index.txt     <game entity name>|id_terminal        (one per line)

The engine's own CShopInventory::LoadInventoryFromJSON parses each shelf, so the item
schema stays byte-compatible with the shipped Inv_*.json files.
"""
import json
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
UEX = os.path.join(HERE, "..", "..", "..", "..", "2026_11_29_19-17-04",
                   "analysis", "plan", "rea", "uex", "items_prices_all.json")
OUTDIR = os.path.join(HERE, "..", "data")

# ---------------------------------------------------------------------------------------------
# THE BINDING TABLE.  One line per shop entity name the engine actually loaded, with an EXPLICIT
# decision -- never a guess.
#
#   (name, 111, "")    -> this shop's stock IS UEX terminal 111
#   (name, None, "why") -> this shop has no items shelf at all (bar / landing service / ship
#                          showroom / rental desk / commodity exchange)
#
# The entity names below are not invented: every one of them was printed by the engine itself in
# Game.log as  CShopInventory::LoadInventoryFromJSON ... shop[<name>]  , i.e. it is a shop the
# client really instantiated.  Re-run  grep -o "shop\[SCShop_[A-Za-z0-9_-]*\]" Game.log  to get the
# current set; anything missing from this table stays EMPTY at runtime and logs why.
#
# Why no fuzzy matching any more: UEX names Orison's shops by PLATFORM (Cloudview Center / Aspire
# Grand / Providence), so a name-only matcher had to guess.  Every guess it made was wrong --
#   SCShop_Orison_Voyager_ExtBar   -> "makau"    (a bar handed Makau's 122 items)
#   SCShop_Ellroys_Small           -> "ellroys"  (Orison has no Ellroy's; Seraphim's stock showed)
#   SCShop_TravelerRentals_OrisonSP-> "cousincrows"
# An empty shop is a bug we can see in the log; a wrong shelf is a bug the player only finds after
# paying for the wrong item.
# ---------------------------------------------------------------------------------------------
BINDINGS = [
    # --- has real UEX stock -------------------------------------------------------------------
    ("SCShop_CousinCrows_Orison",              111, ""),
    ("SCShop_CousinCrows_NonPurchasableShips", 111, "same counter as Cousin Crow's"),
    ("SCShop_Covalex_Orison",                  206, ""),
    ("SCShop_CrusaderShowroomWeaponry_Orison", 268, "Ship Weapons Showroom Orison"),
    ("SCShop_Hospital_Pharmacy_Orison_01",     204, ""),
    ("SCShop_Makau_Orison",                    205, ""),
    ("SCShop_Orison_KelTo",                    121, "Kel-To Cloudview Center"),
    ("SCShop_Whammers_Small",                  867, "Whammer's Cloudview Center (426 = New Babbage)"),

    # --- no items shelf, stated explicitly so nobody re-adds a guess ---------------------------
    ("SCShop_CommEx_TDD_Orison",                     None, "commodity exchange - commodities_prices_all, not items"),
    ("SCShop_CrusaderShowroomBar_Orison",            None, "bar - drinks are commodity rows"),
    ("SCShop_CrusaderShowroom_Orison",               None, "ship showroom - ships live in vehicles_purchases"),
    ("SCShop_Ellroys_Small",                         None, "chain name without a city - ambiguous, would sell another station's stock"),
    ("SCShop_LandingServices_OrisonDockTube_01",     None, "landing service"),
    ("SCShop_LandingServices_OrisonDockTube_02",     None, "landing service"),
    ("SCShop_LandingServices_OrisonDockTube_03",     None, "landing service"),
    ("SCShop_LandingServices_OrisonDockTube_04",     None, "landing service"),
    ("SCShop_LandingServices_OrisonDockTube_05",     None, "landing service"),
    ("SCShop_LandingServices_rs_ext_CRU-LEO1",       None, "landing service"),
    ("SCShop_Orison_CrusaderTour",                   None, "tour desk - no items"),
    ("SCShop_Orison_LandingServices",                None, "landing service"),
    ("SCShop_Orison_Voyager_ExtBar",                 None, "bar"),
    ("SCShop_Orison_Voyager_IntBar",                 None, "bar"),
    ("SCShop_SPGiftshop_Orison",                     None, "gift shop - not tracked by UEX"),
    ("SCShop_TravelerRentals_OrisonSP",              None, "ship rentals - vehicles_rentals"),
]

# The one GUID observed to be unresolvable by the class registry in the 12-12 run.
KNOWN_BAD_GUID = {"b46eae55-2ed3-4008-9635-8fe26a1a3a4c"}
GUID_RE = re.compile(r"^[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-"
                     r"[0-9a-fA-F]{4}-[0-9a-fA-F]{12}$")


def norm(s):
    return re.sub(r"[^a-z0-9]", "", (s or "").lower())


def main():
    with open(UEX, encoding="utf-8") as f:
        rows = json.load(f)["data"]

    by_term = {}
    name_of = {}
    for r in rows:
        tid = r["id_terminal"]
        name_of.setdefault(tid, (r.get("terminal_name") or "").strip())
        guid = (r.get("item_uuid") or "").strip().lower()
        buy = r.get("price_buy") or 0
        if not guid or not GUID_RE.match(guid) or guid in KNOWN_BAD_GUID or buy <= 0:
            continue
        by_term.setdefault(tid, {})
        # A terminal may list the same item more than once (price history). Keep the
        # freshest record by date_modified, then the higher buy price.
        old = by_term[tid].get(guid)
        if old is None or (r.get("date_modified") or 0, buy) > (old.get("date_modified") or 0,
                                                                  old.get("price_buy") or 0):
            by_term[tid][guid] = r

    os.makedirs(OUTDIR, exist_ok=True)
    shelves_path = os.path.join(OUTDIR, "shop_shelves.txt")
    counts = []
    with open(shelves_path, "w", encoding="utf-8", newline="\n") as out:
        out.write("# UEX items_prices_all -> offline shelves; all eligible rows, no cap\n")
        for tid in sorted(by_term):
            items = []
            for guid, r in by_term[tid].items():
                sell = r.get("price_sell") or r["price_buy"]
                items.append({
                    "ID": {"ID": [guid]},
                    "BuyPrice": float(r["price_buy"]),
                    "SellPrice": float(sell),
                    "CurrentInventory": 10.0,
                    "MaxInventory": 100.0,
                    "RentalOfferings": [],
                })
            payload = json.dumps({"Inventory": items}, separators=(",", ":"), ensure_ascii=False)
            counts.append((len(items), tid, name_of[tid]))
            out.write("ID %d %d %s\n" % (tid, len(items), name_of[tid]))
            out.write(payload + "\n")

    index_path = os.path.join(OUTDIR, "shop_index.txt")
    bound = 0
    with open(index_path, "w", encoding="utf-8", newline="\n") as out:
        out.write("# game shop entity name|UEX id_terminal|note   (id 0 = explicitly no items shelf)\n")
        for name, tid, note in sorted(BINDINGS):
            if tid is None:
                out.write("%s|0|%s\n" % (name, note))
                continue
            if tid not in by_term:
                print("!! %s -> terminal %d produced no usable rows" % (name, tid))
                out.write("%s|0|UEX terminal %d had no usable rows\n" % (name, tid))
                continue
            out.write("%s|%d|%s\n" % (name, tid, note or name_of.get(tid, "")))
            bound += 1

    counts.sort(reverse=True)
    print("wrote", os.path.normpath(shelves_path), "terminals:", len(counts),
          "items:", sum(c[0] for c in counts))
    print("largest:", counts[:5])
    print("wrote", os.path.normpath(index_path), "bound shops:", bound, "of", len(BINDINGS),
          "declared")
    for name, tid, note in sorted(BINDINGS):
        print("  %-46s -> %-6s %s" % (name, tid if tid else "none", note))
    return 0


if __name__ == "__main__":
    sys.exit(main())
