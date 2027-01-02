"""Conformance scenario for the Python binding (mirrors src/tests/test_core.c)."""
import os
import sys
import threading
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))
import atto_actors as atto  # noqa: E402

COUNTER = dict(receives={"Inc": "i64", "Get": "unit", "Boom": "unit"},
               sends={"Value": "i64"}, fields={"count": ("i64", 0)})


def counter(t):
    if t.type == "Inc":
        t.set_i64("count", t.get_i64("count") + t.value)
    elif t.type == "Get":
        t.reply("Value", t.get_i64("count"))
    elif t.type == "Boom":
        t.reply("Value", -1)  # staged; must be discarded by the fault
        raise RuntimeError("guest bug")


class ActorTests(unittest.TestCase):
    def setUp(self):
        self.rt = atto.Runtime("cpython")

    def tearDown(self):
        self.rt.close()

    def test_roundtrip_and_isolation(self):
        a = self.rt.spawn("a", atto.Protocol(**COUNTER), counter)
        b = self.rt.spawn("b", atto.Protocol(**COUNTER), counter)
        self.rt.send(a, "Inc", 40)
        self.rt.send(a, "Inc", 2)
        self.rt.send(b, "Inc", 1000)  # same heap offset, different actor
        self.rt.send(a, "Get")
        self.rt.send(b, "Get")
        self.assertEqual(self.rt.run(), 5)
        got = {}
        while True:
            m = self.rt.recv()
            if m is None:
                break
            got[m[0]] = atto.dec_i64(m[2])
        self.assertEqual(got, {a: 42, b: 1000})

    def test_neutral_type_contract(self):
        a = self.rt.spawn("a", atto.Protocol(**COUNTER), counter)
        with self.assertRaises(atto.AttoError) as e:
            self.rt.send(a, "Nope", b"")
        self.assertEqual(e.exception.status, atto.ATTO_E_PROTOCOL)
        with self.assertRaises(atto.AttoError) as e:
            self.rt.send_raw(a, "Inc", b"\x01\x02")
        self.assertEqual(e.exception.status, atto.ATTO_E_PAYLOAD)
        flags = self.rt.spawn("f", atto.Protocol(receives={"Flag": "bool"}), lambda t: None)
        with self.assertRaises(atto.AttoError) as e:
            self.rt.send_raw(flags, "Flag", b"\x02")
        self.assertEqual(e.exception.status, atto.ATTO_E_PAYLOAD)

    def test_guest_fault_isolated(self):
        a = self.rt.spawn("a", atto.Protocol(**COUNTER), counter)
        before = self.rt.stats()["reserved"]
        self.rt.send(a, "Boom")
        self.rt.run()
        self.assertEqual(self.rt.state(a), atto.FAILED)
        self.assertIsNone(self.rt.recv())
        self.assertEqual(self.rt.stats()["reserved"], before - (64 << 10))
        self.assertIn((a, atto.CONTROL_FAILED, atto.ATTO_E_GUEST_FAULT), self.rt.controls())

    def test_admission(self):
        rt = atto.Runtime("cpython", tenant_budget=100_000)
        rt.spawn("a", atto.Protocol(**COUNTER), counter, max_heap=80_000)
        with self.assertRaises(atto.AttoError) as e:
            rt.spawn("b", atto.Protocol(**COUNTER), counter, max_heap=80_000)
        self.assertEqual(e.exception.status, atto.ATTO_E_ADMISSION)
        rt.close()

    def test_wake_ticket_from_thread(self):
        tickets = []

        def body(t):
            if t.type == "Start":
                tickets.append(t.ticket())
            elif t.type == "Done":
                self.assertEqual(t.sender, t.self_id)  # wake = self-resume
                t.send(atto.HOST, "Value", t.value * 2)

        a = self.rt.spawn("w", atto.Protocol(receives={"Start": "unit", "Done": "i64"},
                                             sends={"Value": "i64"}), body)
        self.rt.send(a, "Start")
        self.rt.run()
        th = threading.Thread(target=lambda: tickets[0].wake("Done", 21))
        th.start()
        th.join()
        with self.assertRaises(atto.AttoError) as e:
            tickets[0].wake("Done", 1)
        self.assertEqual(e.exception.status, atto.ATTO_E_TICKET)
        self.rt.run()
        self.assertEqual(atto.dec_i64(self.rt.recv()[2]), 42)

    def test_hot_upgrade_with_rollback(self):
        a = self.rt.spawn("a", atto.Protocol(**COUNTER), counter)
        self.rt.send(a, "Inc", 5)
        self.rt.run()
        v2 = atto.Protocol(receives={"Get": "unit"}, sends={"Value": "f64"}, state_version=2,
                           fields={"count": ("i64", 0), "avg": ("f64", 8)})

        def bad(t):
            t.set_i64("count", 999)
            raise ValueError("migration bug")

        self.rt.upgrade(a, v2, bad)
        self.rt.run()
        self.rt.send(a, "Get")  # old protocol + old handler restored
        self.rt.run()
        self.assertEqual(atto.dec_i64(self.rt.recv()[2]), 5)

        def v2_body(t):
            if t.is_migration:
                self.assertEqual(t.value, 1)  # previous schema version
                t.set_f64("avg", t.get_i64("count") / 2)
            else:
                t.reply("Value", t.get_f64("avg"))

        self.rt.upgrade(a, v2, v2_body)
        self.rt.run()
        self.rt.send(a, "Get")
        self.rt.run()
        self.assertEqual(atto.dec_f64(self.rt.recv()[2]), 2.5)
        kinds = [k for (_, k, _) in self.rt.controls()]
        self.assertEqual(kinds, [atto.CONTROL_ROLLED_BACK, atto.CONTROL_UPGRADED])

    def test_old_mail_finishes_on_the_old_handler(self):
        a = self.rt.spawn("a", atto.Protocol(**COUNTER), counter)
        v2 = atto.Protocol(receives={"Get": "unit"}, sends={"Value": "f64"}, state_version=2,
                           fields={"count": ("i64", 0), "half": ("f64", 8)})

        def body(t):
            if t.is_migration:
                t.set_f64("half", t.get_i64("count") / 2)
            else:
                t.reply("Value", t.get_f64("half"))

        for type_, value in (("Inc", 5), ("Get", None), ("Inc", 2), ("Get", None)):
            self.rt.send(a, type_, value)
        self.rt.upgrade(a, v2, body)  # v2 cannot read Inc
        with self.assertRaises(atto.AttoError) as e:
            self.rt.send(a, "Inc", 1)
        self.assertEqual(e.exception.status, atto.ATTO_E_PROTOCOL)
        self.rt.run()
        self.assertEqual(atto.dec_i64(self.rt.recv()[2]), 5)  # before the last Inc: old handler
        self.assertEqual(atto.dec_f64(self.rt.recv()[2]), 3.5)  # behind it: new handler
        self.assertEqual([k for (_, k, _) in self.rt.controls()], [atto.CONTROL_UPGRADED])

    def test_upgrade_that_waits_too_long(self):
        a = self.rt.spawn("a", atto.Protocol(**COUNTER), counter)
        v2 = atto.Protocol(receives={"Get": "unit"}, sends={"Value": "f64"}, state_version=2)
        ran = []
        self.rt.send(a, "Inc", 5)
        self.rt.upgrade(a, v2, lambda t: ran.append("given up"))
        self.rt.upgrade_limit(a, 60000)
        with self.assertRaises(atto.AttoError) as e:
            self.rt.send(a, "Inc", 1)  # it still waits
        self.assertEqual(e.exception.status, atto.ATTO_E_PROTOCOL)
        self.rt.upgrade_limit(a, 0)
        self.assertEqual(self.rt.controls(), [(a, atto.CONTROL_ROLLED_BACK, atto.ATTO_E_TIMEOUT)])
        with self.assertRaises(atto.AttoError) as e:
            self.rt.upgrade_limit(a, 0)
        self.assertEqual(e.exception.status, atto.ATTO_E_STATE)
        self.rt.send(a, "Inc", 2)
        self.rt.send(a, "Get")
        self.rt.run()
        self.assertEqual(atto.dec_i64(self.rt.recv()[2]), 7)  # no mail was lost
        self.rt.upgrade(a, v2, lambda t: ran.append("next"))
        self.rt.run()
        self.assertEqual(ran, ["next"])

    def test_old_handler_answers_what_it_was_asked(self):
        get = dict(receives={"Get": "unit"}, answers={"Get": "Value"})
        a = self.rt.spawn("a", atto.Protocol(sends={"Value": "i64"}, **get), lambda t: t.reply("Value", 5))
        asked = self.rt.ask(a, "Get", None)
        self.rt.upgrade(a, atto.Protocol(sends={"Value": "f64"}, state_version=2, **get),
                        lambda t: None if t.is_migration else t.reply("Value", 2.5))
        with self.assertRaises(atto.AttoError) as e:
            self.rt.ask(a, "Get", None)  # its answer is changing
        self.assertEqual(e.exception.status, atto.ATTO_E_PROTOCOL)
        self.rt.run()
        self.assertEqual(asked.poll(), ("Value", 5))  # i64, though the actor now sends f64
        self.assertEqual(self.rt.call(a, "Get", None), ("Value", 2.5))

    def test_actor_description(self):
        a = self.rt.spawn("counter", atto.Protocol(**COUNTER), counter)
        j = self.rt.abi_json(a)
        self.assertIn('"substrate":"cpython"', j)
        self.assertIn('"guest_language":"python"', j)
        import json
        self.assertEqual(json.loads(j)["receives"]["Inc"], "i64")

    # ---- merged from PR #1: echo over request/reply with structured values, lifecycle ----

    def test_echo_call_with_structured_values(self):
        def echo(t):
            if t.type == "Echo":
                t.reply("Echoed", {"echoed": t.value})

        e = self.rt.spawn("echo", atto.Protocol(receives={"Echo": "value", "Ignore": "unit"},
                                                sends={"Echoed": "value"}), echo)
        msg = {"z": [1, 2.5, "three", None, True, b"\x00\xff"], "a": atto.ActorRef(e), "nested": {"k": {}}}
        type_, got = self.rt.call(e, "Echo", msg)
        self.assertEqual(type_, "Echoed")
        self.assertEqual(got, {"echoed": msg})
        self.assertIsInstance(got["echoed"]["a"], atto.ActorRef)
        self.assertEqual(atto.enc_value({"b": 1, "a": 2}), atto.enc_value({"a": 2, "b": 1}))  # canonical
        with self.assertRaises(atto.AttoError) as e2:
            self.rt.call(e, "Ignore")
        self.assertEqual(e2.exception.status, atto.ATTO_E_NO_REPLY)
        with self.assertRaises(atto.AttoError) as e3:
            self.rt.send_raw(e, "Echo", b"\x07\x02\x00\x00\x00")  # truncated map
        self.assertEqual(e3.exception.status, atto.ATTO_E_PAYLOAD)

    def test_lifecycle_start_and_stop(self):
        def body(t):
            if t.is_start:
                t.set_i64("n", t.value)
            elif t.is_stop:
                t.send(atto.HOST, "Bye", t.get_i64("n"))
            else:
                t.reply("Value", t.get_i64("n"))

        p = atto.Protocol(receives={"Get": "unit"}, sends={"Value": "i64", "Bye": "i64"},
                          fields={"n": ("i64", 0)}, on_start="i64", on_stop=True)
        a = self.rt.spawn("life", p, body, init=7)
        self.assertEqual(self.rt.call(a, "Get"), ("Value", 7))
        self.rt.stop(a)
        self.rt.run()
        sender, type_, payload = self.rt.recv()
        self.assertEqual((sender, type_, atto.dec_i64(payload)), (a, "Bye", 7))
        self.assertEqual(self.rt.state(a), atto.STOPPED)


if __name__ == "__main__":
    unittest.main()
