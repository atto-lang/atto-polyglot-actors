<?php
// Compiled Atto actors next to PHP actors, using the images `make images` builds.
// Run: php -d ffi.enable=1 tests/native_images.php
declare(strict_types=1);

require __DIR__ . '/../src/AttoActors.php';

use Atto\Actors\{AttoException, NativeImage, Protocol, Runtime, Status, Turn};

$passed = 0; $failed = 0;
function check(bool $ok, string $what): void { global $passed, $failed; if ($ok) { $passed++; } else { $failed++; fwrite(STDERR, "FAIL $what\n"); } }
function expect(int $status, callable $f, string $what): void {
    try { $f(); check(false, "$what (no exception)"); }
    catch (AttoException $e) { check($e->status === $status, "$what got {$e->status}"); }
}
$root = dirname(__DIR__, 3);
passthru('make -s -C ' . escapeshellarg($root) . ' images', $made);
check($made === 0, 'make images');
$images = "$root/build/images";
$manifest = "$images/adds_field.manifest";

$load = fn(string $name, ?string $sha = null, ?string $about = null) => new NativeImage("$images/$name.image", 'Counter', $sha, $about);
$counter = fn(Runtime $rt, ?string $reply = 'Total') => $rt->spawnNative('counter', $load('v1'), 'Add', $reply);
$add = fn(Runtime $rt, int $id, int $n) => $rt->call($id, 'Add', $n)['value'];
$kinds = fn(Runtime $rt) => array_column($rt->controls(), 1);

$rt = new Runtime();
$a = $counter($rt); $b = $counter($rt);
check($rt->call($a, 'Add', 5) === ['type' => 'Total', 'value' => 5], 'call');
check($add($rt, $b, 100) === 100, 'isolation');
$rt->publish($a, $load('doubles'));
check($add($rt, $a, 5) === 15, 'code swap keeps state');
expect(Status::STATE, fn() => $rt->publish($a, $load('renames')), 'a rename is refused');
$rt->publish($a, $rt->loadImage("$images/adds_field.image", 'Counter', manifest: $manifest));
check($add($rt, $a, 1) === 16006, 'migration');
$fields = json_decode($rt->abiJson($a), true)['state_schema']['fields'];
check(array_column($fields, 'name') === ['total', 'seen'], 'real field names');
check(in_array(4, $kinds($rt), true), 'upgraded notice');
$rt->close();

$rt = new Runtime(); // an .attoabi file says whether the actor replies
$a = $rt->spawnNative('a', $load('adds_field', null, "$images/adds_field.attoabi"));
check($rt->call($a, 'Message', 1) === ['type' => 'Reply', 'value' => 1006], 'reply from .attoabi');
$silent = $load('v1', null, "$images/silent.attoabi");
$b = $rt->spawnNative('b', $silent);
expect(Status::NO_REPLY, fn() => $rt->call($b, 'Message', 1), 'a silent actor does not reply');
expect(Status::INVALID_ARG, fn() => $rt->spawnNative('c', $silent, 'Message', 'Total'), 'a reply it cannot send');
expect(Status::ABI_MISMATCH, fn() => $load('v1', null, "$images/adds_field.attoabi"), 'wrong .attoabi');
$rt->close();

$rt = new Runtime();
$native = $counter($rt); $seen = [];
$p = (new Protocol())->receives('Go', 'i64')->receives('Total', 'i64')->sends('Add', 'i64');
$relay = $rt->spawn('relay', $p, function (Turn $t) use ($native, &$seen): void {
    if ($t->type === 'Go') { $t->send($native, 'Add', $t->value()); } else { $seen[] = $t->value(); }
});
$rt->send($relay, 'Go', 20); $rt->send($relay, 'Go', 22);
$rt->run();
check($seen === [20, 42], 'a PHP actor talks to a compiled one');
expect(Status::NO_SUCH_ACTOR, fn() => $rt->publish($relay, $load('v1')), 'publish to a PHP actor');
expect(Status::STATE, fn() => $rt->upgrade($native, (new Protocol())->state(2), fn(Turn $t) => null), 'upgrade a compiled actor');
$rt->close();

$rt = new Runtime();
$a = $counter($rt); $b = $counter($rt); $quiet = $counter($rt, null);
expect(Status::GUEST_FAULT, fn() => $add($rt, $a, -5), 'native panic');
check($rt->state($a) === Status::FAILED, 'failed state');
expect(Status::NO_REPLY, fn() => $rt->call($quiet, 'Add', 1), 'no reply type');
check($add($rt, $b, 13) === 13, 'sibling still runs');
$rt->publish($b, $load('converts')); // the fixture refuses to convert 13
check($add($rt, $b, 1) === 14 && in_array(5, $kinds($rt), true), 'failed migration rolls back');
$rt->close();

$sha = trim(file_get_contents("$images/v1.sha256"));
$load('v1', $sha);
expect(Status::INVALID_ARG, fn() => $load('doubles', $sha), 'wrong digest');
expect(Status::ABI_MISMATCH, fn() => $load('unstubbed'), 'no stub');
expect(Status::ABI_MISMATCH, fn() => $load('v1', null, $manifest), 'wrong manifest');
try { $load('missing'); check(false, 'missing file'); }
catch (AttoException) { check(false, 'missing file reached the core'); }
catch (\RuntimeException) { check(true, 'missing file'); }
try { $load('v1', 'abcd'); check(false, 'short digest'); } catch (\ValueError) { check(true, 'short digest'); }

echo "php native images: $passed passed, $failed failed\n";
exit($failed === 0 ? 0 : 1);
