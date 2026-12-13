# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the compiled gun selection collection with bounded engine stubs.

Consumes Champollion assembly from the newly compiled PEX. This checks actual
Papyrus control flow, not live VM scheduling, hit delivery, or turret eligibility.
"""
from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import sys
from pathlib import Path

spec = importlib.util.spec_from_file_location(
    "component_payment", Path(__file__).with_name("Test-ClipboardComponentPayment.py"))
module = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = module
spec.loader.exec_module(module)
CompiledManager, Ref = module.CompiledManager, module.Ref


class World:
    stub_self = {"unregisterselectionevents"}

    def __init__(self, candidates=None, selecting=True):
        self.self_ref = Ref("selection-method")
        self.manager, self.tool = Ref("manager"), Ref("tool")
        self.alias, self.player = Ref("collection"), Ref("player")
        self.fields = {"selecttoggle": selecting,
                       "::workshop_object_collection_var": self.alias,
                       "::player_ref_var": self.player}
        self.manual = candidates if selecting else [Ref("wrong-manual-pool")]
        self.selected = candidates if not selecting else [Ref("wrong-selected-pool")]
        self.members = [Ref("previous-member")]
        self.events, self.effects, self.issues = [], [], []
        self.active, self.destroyed, self.registered = True, False, False
        self.hooks = {}

    def effect(self, name, *args):
        self.effects.append((name, *args))
        hook = self.hooks.get(name)
        if hook:
            hook(self)

    def method(self, receiver, name, args):
        name = name.lower()
        assert receiver is not None, ("Method invoked on None", name)
        if receiver is self.self_ref:
            if name == "ismethoddestroyed": return self.destroyed
            if name == "getclipboardmanager": return self.manager
            if name == "getparenttool": return self.tool
            if name == "unregisterselectionevents":
                self.registered = False
                self.effect("unregister")
                return None
            if name == "registerforhitevent":
                assert args[:2] == [self.alias, self.player]
                self.registered = True
                self.effect("register")
                return None
        if receiver is self.manager:
            if name == "canhandlemanualselection": return self.active
            if name in ("getmanualselectableobjectpool", "getselectedobjects"):
                result = self.manual if name == "getmanualselectableobjectpool" else self.selected
                self.effect("discover", name)
                return result
        if receiver is self.alias:
            if name == "removeall":
                self.members.clear()
                self.effect("clear")
                return None
            if name == "addref":
                assert args[0] is not None, "None forwarded to collection AddRef"
                self.members.append(args[0])
                self.effect("add", args[0])
                return None
        raise AssertionError((receiver, name, args))

    def static(self, owner, name, args):
        assert (owner.lower(), name.lower()) == ("clipboardextension", "logissue"), (owner, name)
        self.issues.append(args[0])
        self.effect("log")


def run_suite(program):
    cases = []

    def run(name, world, rebuild=True):
        program.run(world, "RegisterForSelectionHits", [rebuild])
        cases.append(name)
        return world

    first, second = Ref("first"), Ref("second")
    for selecting in (True, False):
        world = run(f"sparse-pool-selecting-{selecting}", World([None, first, None, second, None], selecting))
        assert world.members == [first, second] and world.registered
        assert len(world.issues) == 4
        for message, index in zip(world.issues, (0, 2, 4)):
            assert f"index={index}; count=5" in message
            assert "manager=" in message and "tool=" in message and "method=" in message
        assert "skipped None=3" in world.issues[-1]
        expected = "manual selectable objects" if selecting else "selected objects"
        assert all(f"pool={expected}" in message for message in world.issues)

    valid = [Ref(str(i)) for i in range(1059)]
    large = [None] + valid[:127] + [None] + valid[127:] + [None]
    world = run("1062-entries-with-holes", World(large))
    assert world.members == valid and world.registered
    assert "index=1061; count=1062" in world.issues[-2]

    world = run("valid-pool-stays-quiet", World([first, second]))
    assert world.members == [first, second] and not world.issues and world.registered

    for pool in (None, []):
        world = run(f"empty-pool-{pool}", World(pool))
        assert not world.members and not world.issues and world.registered

    world = run("all-missing-bounded-diagnostics", World([None] * 20))
    assert not world.members and world.registered
    assert len(world.issues) == 9 and "skipped None=20" in world.issues[-1]
    assert "index=7; count=20" in world.issues[-2]

    for rebuild in (True, False):
        world = World([first])
        world.fields["::workshop_object_collection_var"] = None
        run(f"missing-alias-rebuild-{rebuild}", world, rebuild)
        assert [e[0] for e in world.effects] == ["log", "unregister"]
        assert "collection is None" in world.issues[0] and not world.registered

    world = World([None, first])
    world.tool = None
    run("missing-tool-diagnostic-context", world)
    assert world.members == [first] and len(world.issues) == 2

    for field in ("active", "destroyed", "manager"):
        world = World([first])
        setattr(world, field, {"active": False, "destroyed": True, "manager": None}[field])
        run(f"unavailable-owner-{field}", world)
        assert [e[0] for e in world.effects] == ["unregister"]

    replacement = Ref("new-owner-member")

    def replace_owner(world):
        world.active = False
        world.members[:] = [replacement]

    for step in ("discover", "clear", "add", "log", "register"):
        world = World([None, first, second] if step == "log" else [first, second])
        world.hooks[step] = replace_owner
        run(f"ownership-lost-during-{step}", world)
        assert world.members == [replacement] and not world.registered
        effects = [e[0] for e in world.effects]
        remaining = effects[effects.index(step) + 1:]
        assert not any(e in ("clear", "add", "register") for e in remaining)

    world = World([first])
    previous = list(world.members)
    run("registration-without-rebuild", world, False)
    assert world.members == previous and world.effects == [("register",)]

    world = World([None, first])
    world.hooks["discover"] = lambda w: w.fields.update(selecttoggle=False)
    run("diagnostic-pool-name-snapshotted", world)
    assert world.members == [first]
    assert all("pool=manual selectable objects" in message for message in world.issues)

    world = World([first, second])
    world.hooks["add"] = lambda w: w.manual.__setitem__(1, None)
    run("entry-becomes-none-before-consumption", world)
    assert world.members == [first] and world.registered
    assert "index=1; count=2" in world.issues[0]

    return cases


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--assembly", required=True, type=Path)
    parser.add_argument("--report", required=True, type=Path)
    args = parser.parse_args()
    assembly = args.assembly.read_bytes()
    cases = run_suite(CompiledManager(assembly.decode("utf-8-sig")))
    report = {"result": "passed", "assembly": str(args.assembly.resolve()),
              "assembly_sha256": hashlib.sha256(assembly).hexdigest(), "cases": cases,
              "scope": "Compiled Papyrus control flow with engine stubs; no live game validation"}
    args.report.parent.mkdir(parents=True, exist_ok=True)
    args.report.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(f"Selection collection passed: {len(cases)} compiled control-flow cases.")


if __name__ == "__main__":
    main()
