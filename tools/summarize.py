import re
import sys

path = sys.argv[1] if len(sys.argv) > 1 else "out/dump.cs"

CLASS_RE = re.compile(r"^(?:public |internal |private )?(?:sealed |abstract |static )*(?:class|struct|enum|interface) (\w+)")
METHOD_RE = re.compile(r"^\t(?:public |private |protected |internal |static |virtual |override |sealed |abstract |extern |readonly |new )*[\w<>\[\],. ]+\s+(\w+)\s*\(")
FIELD_RE = re.compile(r"^\t(?:public |private |protected |internal |static |readonly |const |new )*[\w<>\[\],. ?]+ (\w+); // 0x[0-9A-Fa-f]+")

TARGET_CLASS = re.compile(
    r"Currency|Resource|Wallet|Balance|Upgrade|LevelUp|BattlePass|Premium|AdsController|AdsManager|AdManager|"
    r"Merge.*Cost|Summon.*Cost|CardCost|Energy|Shop|Market|Store|Purchase|PlayerProfile|PlayerInfo|GameState|UserState|SaveManager|ServerApi|Reward",
    re.I,
)

TARGET_MEMBER = re.compile(
    r"Currency|Resource|Balance|Add|Spend|Sub|Pay|Cost|Price|Upgrade|LevelUp|Premium|Pass|Ad\b|Ads|Show|Merge|Summon|Energy|Buy|Purchase|Reward|Count|Gem|Gold|Rune|Emerald|Coin|Crystal|CanMerge|CanUpgrade|IsEnough|HasEnough",
    re.I,
)

classes = []
cur = None
for line in open(path, encoding="utf-8", errors="replace"):
    line = line.rstrip("\n")
    m = CLASS_RE.match(line)
    if m:
        cur = {"head": line, "fields": [], "methods": [], "name": m.group(1)}
        classes.append(cur)
        continue
    if cur is None:
        continue
    if line == "}":
        cur = None
        continue
    if line.startswith("\t\t"):
        continue
    if FIELD_RE.match(line):
        cur["fields"].append(line.strip())
    elif METHOD_RE.match(line):
        cur["methods"].append(line.strip())

print(f"total classes: {len(classes)}")
for c in classes:
    name_hit = bool(TARGET_CLASS.search(c["name"]))
    member_hits = [m for m in c["methods"] if TARGET_MEMBER.search(m)][:12]
    field_hits = [f for f in c["fields"] if TARGET_MEMBER.search(f)][:12]
    if not name_hit and not member_hits and not field_hits:
        continue
    if not name_hit and len(member_hits) < 2 and len(field_hits) < 2:
        continue
    print("\n=== " + c["head"])
    if field_hits:
        print("  fields:")
        for f in field_hits:
            print("    " + f)
    if member_hits:
        print("  methods:")
        for m in member_hits:
            print("    " + m)
