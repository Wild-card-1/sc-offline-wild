#!/usr/bin/env python3
"""Build the offline ordinary-shop shelf (data/shop_inventory.json) from UEX item prices.

The game loads ONE global CShopInventory for all ordinary (CEntityComponentShopUIProvider)
shops: sub_1450AD9A0 issues `sss-shop.inventory.global.get`, and its callback
sub_1450512F0 parses the returned JSON with CShopInventory::LoadInventoryFromJSON
(0x1451750E0). Offline that RPC fails, so shop_local injects this file instead.

Design (per the 2026-12-12 decision): a small, FIXED set of items per terminal, not the
whole 24k-row UEX feed -- loading everything at once would blow up the game. Only items
with a GUID (item_uuid == EntityClassGUID) and a positive price are eligible. Terminals
are chosen fixed (Orison first, then the main landing zones) so the shelf is deterministic.

Output format is byte-for-byte the engine's own Inv_*.json schema:
  {"Inventory":[{"ID":{"ID":["<guid>"]},"BuyPrice":f,"SellPrice":f,
                 "CurrentInventory":f,"MaxInventory":f,"RentalOfferings":[]}, ...]}

Sell price: price_sell when the feed has one, else price_buy (the user's "treat it as the
sell price, keep it simple" rule). Both are what the buy/sell hooks use locally.
"""
import json
import os
import sys

UEX = os.path.join(os.path.dirname(__file__), "..", "..", "..", "..",
                   "2026_11_29_19-17-04", "analysis", "plan", "rea", "uex",
                   "items_prices_all.json")
OUT = os.path.join(os.path.dirname(__file__), "..", "data", "shop_inventory.json")

# Fixed terminal subset (id_terminal). Orison's five ordinary shops first, then a few
# main landing-zone shops so the global shelf has something everywhere.
TERMINALS = [
    111, 204, 205, 206, 268,          # Orison: Cousin Crow's, Pharmacy, Makau, Covalex, Ship Weapons
    107, 108, 142, 203, 261,          # CenterMass A18/NB, Shubin NB, Pharmacy Lorville, Pharmacy NB
    113, 114, 426, 423, 340,          # Cubby A18, Dumper's A18, Whammer's/Cly's NB, Technotic Grimhex
]
PER_TERMINAL = 12                     # fixed count per terminal
CURRENT_INVENTORY = 10.0              # enough to buy a few and have some to sell back
MAX_INVENTORY = 100.0
MAX_TOTAL = 180                       # hard cap on the whole global shelf


def main():
    with open(UEX, encoding="utf-8") as f:
        rows = json.load(f)["data"]
    by_term = {}
    for r in rows:
        by_term.setdefault(r["id_terminal"], []).append(r)

    picked = {}   # guid -> {name, buy, sell}
    order = []
    for tid in TERMINALS:
        eligible = [r for r in by_term.get(tid, [])
                    if r.get("item_uuid") and r.get("price_buy", 0) > 0]
        # Stable: feed order is by id, so this is deterministic.
        for r in eligible[:PER_TERMINAL]:
            g = r["item_uuid"].lower()
            if g in picked:
                continue
            sell = r.get("price_sell", 0) or r["price_buy"]
            picked[g] = {"name": r.get("item_name", ""), "buy": r["price_buy"], "sell": sell}
            order.append(g)
            if len(order) >= MAX_TOTAL:
                break
        if len(order) >= MAX_TOTAL:
            break

    inv = []
    for g in order:
        it = picked[g]
        inv.append({
            "ID": {"ID": [g]},
            "BuyPrice": float(it["buy"]),
            "SellPrice": float(it["sell"]),
            "CurrentInventory": CURRENT_INVENTORY,
            "MaxInventory": MAX_INVENTORY,
            "RentalOfferings": [],
        })
    doc = {"Inventory": inv}
    os.makedirs(os.path.dirname(OUT), exist_ok=True)
    with open(OUT, "w", encoding="utf-8") as f:
        json.dump(doc, f, separators=(",", ":"))

    print("wrote", os.path.normpath(OUT))
    print("items:", len(inv), "from", len(TERMINALS), "terminals")
    orison = sum(1 for g in order if g in {(r.get("item_uuid") or "").lower()
                                            for t in (111, 204, 205, 206, 268)
                                            for r in by_term.get(t, [])})
    print("orison-origin items:", orison)
    for g in order[:8]:
        print("  ", picked[g]["name"][:34], "| buy", picked[g]["buy"], "sell", picked[g]["sell"])
    if len(inv) > MAX_TOTAL:
        print("ERROR: exceeded cap", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
