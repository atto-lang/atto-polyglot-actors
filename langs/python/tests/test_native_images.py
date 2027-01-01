"""Compiled Atto actors next to Python actors in one runtime.

NativeImages uses the hand-written images `make images` builds. CompiledImages
needs real compiler output: scripts/test-native-images.sh sets ATTO_COMPILED_IMAGES.
"""
import hashlib
import json
import os
import subprocess
import sys
import tempfile
import threading
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
import atto_actors as atto  # noqa: E402

ROOT = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", ".."))


def fixture(name):
    return os.path.join(ROOT, "build", "images", name + ".image")


class Base(unittest.TestCase):
    def setUp(self):
        self.rt = atto.Runtime()
        self.addCleanup(self.rt.close)

    def fails(self, status, f, *args, **kw):
        with self.assertRaises(atto.AttoError) as e:
            f(*args, **kw)
        self.assertEqual(e.exception.status, status)


@unittest.skipUnless(atto.NATIVE_IMAGES, "no native image support on this platform")
class NativeImages(Base):
    @classmethod
    def setUpClass(cls):
        subprocess.run(["make", "-s", "-C", ROOT, "images"], check=True)

    def counter(self, image="v1", **kw):
        kw = {"message": "Add", "reply": "Total", **kw}
        return self.rt.spawn_native("counter", self.rt.load_image(fixture(image), "Counter"), **kw)

    def test_call_and_isolation(self):
        a, b = self.counter(), self.counter()
        self.assertEqual(self.rt.call(a, "Add", 5), ("Total", 5))
        self.assertEqual(self.rt.call(b, "Add", 100), ("Total", 100))
        self.assertEqual(self.rt.call(a, "Add", -7), ("Total", -2))
        abi = json.loads(self.rt.abi_json(a))
        self.assertEqual((abi["guest_language"], abi["receives"]), ("atto", {"Add": "i64"}))

    def test_a_python_actor_talks_to_a_native_one(self):
        native, seen = self.counter(), []

        def relay(t):
            if t.type == "Go":
                t.send(native, "Add", t.value)
            else:
                seen.append(t.value)  # the native actor's reply

        p = atto.Protocol(receives={"Go": "i64", "Total": "i64"}, sends={"Add": "i64"})
        relay_id = self.rt.spawn("relay", p, relay)
        self.rt.send(relay_id, "Go", 20)
        self.rt.send(relay_id, "Go", 22)
        self.rt.run()
        self.assertEqual(seen, [20, 42])

    def test_publish_swaps_code_and_migrates_state(self):
        a = self.counter()
        load = lambda name: self.rt.load_image(fixture(name), "Counter")  # noqa: E731
        self.assertEqual(self.rt.call(a, "Add", 5)[1], 5)
        self.rt.publish(a, load("doubles"))
        self.assertEqual(self.rt.call(a, "Add", 5)[1], 15)
        self.fails(atto.ATTO_E_STATE, self.rt.publish, a, load("renames"))
        self.rt.publish(a, load("adds_field"))
        self.assertEqual(self.rt.call(a, "Add", 1)[1], 16006)
        self.assertIn(atto.CONTROL_UPGRADED, [k for _, k, _ in self.rt.controls()])

    def test_a_failed_migration_keeps_the_old_actor(self):
        a = self.counter()
        self.rt.call(a, "Add", 13)  # the fixture refuses to convert 13
        self.rt.publish(a, self.rt.load_image(fixture("converts"), "Counter"))
        self.assertEqual(self.rt.call(a, "Add", 1)[1], 14)
        self.assertIn(atto.CONTROL_ROLLED_BACK, [k for _, k, _ in self.rt.controls()])

    def test_a_native_panic_fails_only_that_actor(self):
        a, b = self.counter(), self.counter()
        self.fails(atto.ATTO_E_GUEST_FAULT, self.rt.call, a, "Add", -5)
        self.assertEqual(self.rt.state(a), atto.FAILED)
        self.assertEqual(self.rt.call(b, "Add", 1)[1], 1)

    def test_no_reply_type_means_no_reply(self):
        self.fails(atto.ATTO_E_NO_REPLY, self.rt.call, self.counter(reply=None), "Add", 1)

    def test_refused_images(self):
        self.fails(atto.ATTO_E_ABI_MISMATCH, self.counter, "unstubbed")
        self.fails(atto.ATTO_E_PROTOCOL, self.counter, "text_mail")
        with self.assertRaises(FileNotFoundError):
            self.counter("missing")
        with open(fixture("v1"), "rb") as f:
            digest = hashlib.sha256(f.read()).hexdigest()
        self.rt.load_image(fixture("v1"), "Counter", sha256=digest)
        self.fails(atto.ATTO_E_INVALID_ARG, self.rt.load_image, fixture("doubles"), "Counter", sha256=digest)
        with self.assertRaises(ValueError):
            self.rt.load_image(fixture("v1"), "Counter", sha256="abcd")
        with tempfile.NamedTemporaryFile("w", suffix=".manifest") as f:
            f.write("atto.actor.state-manifest.v1\nend\n")
            f.flush()
            self.fails(atto.ATTO_E_ABI_MISMATCH, self.rt.load_image, fixture("v1"), "Counter", manifest=f.name)

    def test_attoabi_says_whether_it_replies(self):
        def load(image, abi):
            return self.rt.load_image(fixture(image), "Counter", manifest=fixture(abi)[:-len("image")] + "attoabi")
        a = self.rt.spawn_native("a", load("adds_field", "adds_field"))
        self.assertEqual(self.rt.call(a, "Message", 1), ("Reply", 1006))
        silent = load("v1", "silent")
        b = self.rt.spawn_native("b", silent)
        self.fails(atto.ATTO_E_NO_REPLY, self.rt.call, b, "Message", 1)
        self.fails(atto.ATTO_E_INVALID_ARG, self.rt.spawn_native, "c", silent, reply="Total")
        self.fails(atto.ATTO_E_ABI_MISMATCH, load, "v1", "adds_field")

    def test_publish_and_upgrade_stay_apart(self):
        native = self.counter()
        p = atto.Protocol(receives={"Go": "unit"}, state_version=2)
        python = self.rt.spawn("p", atto.Protocol(receives={"Go": "unit"}), lambda t: None)
        self.fails(atto.ATTO_E_NO_SUCH_ACTOR, self.rt.publish, python, self.rt.load_image(fixture("v1"), "Counter"))
        self.fails(atto.ATTO_E_STATE, self.rt.upgrade, native, p, lambda t: None)
        self.assertEqual(self.rt.call(native, "Add", 1)[1], 1)

    def test_two_runtimes_share_an_image(self):
        image = self.rt.load_image(fixture("v1"), "Counter")
        with atto.Runtime() as other:
            a = self.rt.spawn_native("a", image, "Add", "Total")
            b = other.spawn_native("b", image, "Add", "Total")
            del image  # live actors keep it
            self.assertEqual(other.call(b, "Add", 7)[1], 7)
            self.assertEqual(self.rt.call(a, "Add", 1)[1], 1)

    def test_several_threads_pump(self):
        actors = [self.counter(reply=None) for _ in range(4)]
        for i in range(200):
            for a in actors:
                self.rt.send(a, "Add", i)
        ran = []
        threads = [threading.Thread(target=lambda: ran.append(self.rt.run())) for _ in range(4)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        self.assertEqual(sum(ran), 4 * 201)  # one START and 200 messages each
        self.assertEqual([self.rt.state(a) for a in actors], [atto.RUNNING] * 4)


@unittest.skipUnless(os.environ.get("ATTO_COMPILED_IMAGES"), "run by scripts/test-native-images.sh")
class CompiledImages(Base):
    def load(self, name):
        path = os.path.join(os.environ["ATTO_COMPILED_IMAGES"], name)
        return self.rt.load_image(path + ".image", "Counter", manifest=path + ".attoabi")

    def test_compiled_actor_from_python(self):
        a = self.rt.spawn_native("counter", self.load("counter-v1"), message="Add")
        self.assertEqual(self.rt.call(a, "Add", 5), ("Reply", 5))
        self.rt.publish(a, self.load("counter-v2"))
        self.assertEqual(self.rt.call(a, "Add", 5), ("Reply", 15))
        self.rt.publish(a, self.load("counter-v4-schema"))
        self.assertEqual(self.rt.call(a, "Add", 1), ("Reply", 16001))
        fields = [f["name"] for f in json.loads(self.rt.abi_json(a))["state_schema"]["fields"]]
        self.assertEqual(fields, ["total", "seen"])


if __name__ == "__main__":
    unittest.main()
