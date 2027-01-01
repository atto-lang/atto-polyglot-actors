package io.github.attolang.actors;

import java.nio.file.Files;
import java.nio.file.NoSuchFileException;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.HexFormat;
import java.util.List;

import static io.github.attolang.actors.ActorsTest.check;
import static io.github.attolang.actors.ActorsTest.expect;

/** Compiled Atto actors next to Java actors, using the images `make images` builds. */
public final class NativeImagesTest {
    static final Path IMAGES = Path.of(System.getProperty("atto.root", "../.."), "build", "images");

    static NativeImage load(Runtime rt, String name) throws Exception {
        return rt.loadImage(IMAGES.resolve(name + ".image"), "Counter");
    }

    static long counter(Runtime rt) throws Exception { return rt.spawnNative("counter", load(rt, "v1"), "Add", "Total"); }
    static long add(Runtime rt, long id, long n) { return (long) rt.call(id, "Add", n).value(); }
    static boolean control(Runtime rt, int kind) { return rt.controls().stream().anyMatch(c -> c.kind() == kind); }

    public static void main(String[] args) throws Exception {
        Path manifest = IMAGES.resolve("adds_field.manifest");
        try (Runtime rt = new Runtime()) {
            long a = counter(rt), b = counter(rt);
            check(rt.call(a, "Add", 5L).equals(new Runtime.Reply("Total", 5L)), "call");
            check(add(rt, b, 100) == 100, "isolation");
            rt.publish(a, load(rt, "doubles"));
            check(add(rt, a, 5) == 15, "code swap keeps state");
            expect(Status.STATE, () -> rt.publish(a, load(rt, "renames")), "a rename is refused");
            rt.publish(a, rt.loadImage(IMAGES.resolve("adds_field.image"), "Counter", null, manifest));
            check(add(rt, a, 1) == 16006, "migration");
            String abi = rt.abiJson(a);
            check(abi.contains("\"total\"") && abi.contains("\"seen\""), "real field names " + abi);
            check(control(rt, Status.CONTROL_UPGRADED), "upgraded notice");
        }
        try (Runtime rt = new Runtime()) { // an .attoabi file says whether the actor replies
            Path adds = IMAGES.resolve("adds_field.attoabi");
            long a = rt.spawnNative("a", rt.loadImage(IMAGES.resolve("adds_field.image"), "Counter", null, adds), "Message", null);
            check(rt.call(a, "Message", 1L).equals(new Runtime.Reply("Reply", 1006L)), "reply from .attoabi");
            NativeImage silent = rt.loadImage(IMAGES.resolve("v1.image"), "Counter", null, IMAGES.resolve("silent.attoabi"));
            long b = rt.spawnNative("b", silent, "Message", null);
            expect(Status.NO_REPLY, () -> rt.call(b, "Message", 1L), "a silent actor does not reply");
            expect(Status.INVALID_ARG, () -> rt.spawnNative("c", silent, "Message", "Total"), "a reply it cannot send");
            expect(Status.ABI_MISMATCH, () -> rt.loadImage(IMAGES.resolve("v1.image"), "Counter", null, adds), "wrong .attoabi");
        }
        try (Runtime rt = new Runtime()) {
            long compiled = counter(rt);
            List<Object> seen = new ArrayList<>();
            long relay = rt.spawn("relay", new Protocol().receives("Go", "i64").receives("Total", "i64").sends("Add", "i64"), t -> {
                if (t.type.equals("Go")) t.send(compiled, "Add", t.value()); else seen.add(t.value());
            });
            rt.send(relay, "Go", 20L);
            rt.send(relay, "Go", 22L);
            rt.run();
            check(seen.equals(List.of(20L, 42L)), "a Java actor talks to a compiled one " + seen);
            expect(Status.NO_SUCH_ACTOR, () -> rt.publish(relay, load(rt, "v1")), "publish to a Java actor");
            expect(Status.STATE, () -> rt.upgrade(compiled, new Protocol().state(2), t -> {}), "upgrade a compiled actor");
        }
        try (Runtime rt = new Runtime()) {
            long a = counter(rt), b = counter(rt), quiet = rt.spawnNative("quiet", load(rt, "v1"), "Add", null);
            expect(Status.GUEST_FAULT, () -> add(rt, a, -5), "native panic");
            check(rt.state(a) == Status.FAILED, "failed state");
            expect(Status.NO_REPLY, () -> rt.call(quiet, "Add", 1L), "no reply type");
            check(add(rt, b, 13) == 13, "sibling still runs");
            rt.publish(b, load(rt, "converts")); // the fixture refuses to convert 13
            check(add(rt, b, 1) == 14 && control(rt, Status.CONTROL_ROLLED_BACK), "failed migration rolls back");
        }
        try (Runtime rt = new Runtime()) {
            byte[] digest = HexFormat.of().parseHex(Files.readString(IMAGES.resolve("v1.sha256")).strip());
            NativeImage image = rt.loadImage(IMAGES.resolve("v1.image"), "Counter", digest, null);
            long a = rt.spawnNative("counter", image, "Add", "Total");
            image.close();
            check(add(rt, a, 2) == 2, "a live actor keeps a closed image");
            expect(Status.INVALID_ARG, () -> rt.loadImage(IMAGES.resolve("doubles.image"), "Counter", digest, null), "wrong digest");
            expect(Status.ABI_MISMATCH, () -> load(rt, "unstubbed"), "no stub");
            expect(Status.ABI_MISMATCH, () -> rt.loadImage(IMAGES.resolve("v1.image"), "Counter", null, manifest), "wrong manifest");
            boolean missing = false;
            try { load(rt, "missing"); } catch (NoSuchFileException e) { missing = true; }
            check(missing, "missing file");
        }
        System.out.println("java native images: " + ActorsTest.passed + " passed, " + ActorsTest.failures + " failed");
        System.exit(ActorsTest.failures == 0 ? 0 : 1);
    }
}
