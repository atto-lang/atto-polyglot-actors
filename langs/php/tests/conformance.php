<?php
// Conformance scenario for the PHP binding (mirrors src/tests/test_core.c).
// Run: php -d ffi.enable=1 tests/conformance.php
declare(strict_types=1);

require __DIR__ . '/../src/AttoActors.php';

use Atto\Actors\{ActorRef, AttoException, Bytes, Codec, Protocol, Runtime, Status, Turn, Values};

$passed = 0; $failed = 0;
function check(bool $ok, string $what): void { global $passed, $failed; if ($ok) { $passed++; } else { $failed++; fwrite(STDERR, "FAIL $what\n"); } }
function expect(int $status, callable $f, string $what): void {
    try { $f(); check(false, "$what (no exception)"); }
    catch (AttoException $e) { check($e->status === $status, "$what got {$e->status}"); }
}
function counterProto(): Protocol {
    return (new Protocol())->receives('Inc', 'i64')->receives('Get', 'unit')->receives('Boom', 'unit')
        ->sends('Value', 'i64')->state(1)->field('count', 'i64', 0);
}
$counter = function (Turn $t): void {
    match ($t->type) {
        'Inc' => $t->setI64('count', $t->getI64('count') + $t->value()),
        'Get' => $t->reply('Value', $t->getI64('count')),
        'Boom' => (function () use ($t) { $t->reply('Value', -1); throw new \LogicException('guest bug'); })(),
        default => null,
    };
};

$rt = new Runtime();
$a = $rt->spawn('a', counterProto(), $counter);
$b = $rt->spawn('b', counterProto(), $counter);
$rt->send($a, 'Inc', 40); $rt->send($a, 'Inc', 2); $rt->send($b, 'Inc', 1000);
$rt->send($a, 'Get'); $rt->send($b, 'Get');
check($rt->run() === 5, 'five turns');
$got = [];
// Per-actor FIFO does not impose a global ordering on independent replies.
while (($m = $rt->recv()) !== null) {
    check($m['type'] === 'Value' && !array_key_exists($m['sender'], $got), 'one Value per sender');
    $got[$m['sender']] = Codec::decode('i64', $m['payload']);
}
check(count($got) === 2 && ($got[$a] ?? null) === 42 && ($got[$b] ?? null) === 1000, 'round trip + isolation');
check(Codec::decode('i64', Codec::encode('i64', -5)) === -5, 'negative i64 round trip');
$rt->close();

$rt = new Runtime();
$a = $rt->spawn('a', counterProto(), $counter);
expect(Status::PROTOCOL, fn() => $rt->sendRaw($a, 'Nope', ''), 'undeclared type');
expect(Status::PAYLOAD, fn() => $rt->sendRaw($a, 'Inc', "\x01\x02"), 'short i64');
$f = $rt->spawn('f', (new Protocol())->receives('Flag', 'bool'), fn(Turn $t) => null);
expect(Status::PAYLOAD, fn() => $rt->sendRaw($f, 'Flag', "\x02"), 'bool must be 0/1');
$rt->close();

$rt = new Runtime();
$a = $rt->spawn('a', counterProto(), $counter);
$before = $rt->stats()['reserved'];
$rt->send($a, 'Boom');
$rt->run();
check($rt->state($a) === Status::FAILED, 'failed state');
check($rt->recv() === null, 'staged send discarded');
check($rt->stats()['reserved'] === $before - 65536, 'budget refunded');
check($rt->controls() === [[$a, Status::CONTROL_FAILED, Status::GUEST_FAULT]], 'control notice');
$rt->close();

$rt = new Runtime('zend', 100000);
$rt->spawn('a', counterProto(), $counter, 80000);
expect(Status::ADMISSION, fn() => $rt->spawn('b', counterProto(), $counter, 80000), 'admission');
$rt->close();

$rt = new Runtime();
$ticket = null;
$a = $rt->spawn('w', (new Protocol())->receives('Start', 'unit')->receives('Done', 'i64')->sends('Value', 'i64'),
    function (Turn $t) use (&$ticket): void {
        if ($t->type === 'Start') { $ticket = $t->ticket(); }
        else { $t->send(Status::HOST, 'Value', $t->value() * 2); }
    });
$rt->send($a, 'Start');
$rt->run();
$ticket->wake('Done', 21);          // PHP has no threads by default: woken from outside the turn
expect(Status::TICKET, fn() => $ticket->wake('Done', 1), 'ticket is one-shot');
$rt->run();
check(Codec::decode('i64', $rt->recv()['payload']) === 42, 'woken');
$rt->close();

$rt = new Runtime();
$a = $rt->spawn('a', counterProto(), $counter);
$rt->send($a, 'Inc', 5);
$rt->run();
$v2 = fn() => (new Protocol())->receives('Get', 'unit')->sends('Value', 'f64')->state(2)
    ->field('count', 'i64', 0)->field('avg', 'f64', 8);
$rt->upgrade($a, $v2(), function (Turn $t): void { $t->setI64('count', 999); throw new \LogicException('migration bug'); });
$rt->run();
$rt->send($a, 'Get');
$rt->run();
check(Codec::decode('i64', $rt->recv()['payload']) === 5, 'rollback restored heap + handler');
$rt->upgrade($a, $v2(), function (Turn $t): void {
    if ($t->isMigration()) { $t->setF64('avg', $t->getI64('count') / 2); }
    else { $t->reply('Value', $t->getF64('avg')); }
});
$rt->run();
$rt->send($a, 'Get');
$rt->run();
check(Codec::decode('f64', $rt->recv()['payload']) === 2.5, 'migrated state');
check(array_column($rt->controls(), 1) === [Status::CONTROL_ROLLED_BACK, Status::CONTROL_UPGRADED], 'upgrade controls');
$rt->close();

$rt = new Runtime();
$a = $rt->spawn('a', counterProto(), $counter);
$rt->send($a, 'Inc', 5);
$rt->send($a, 'Get');
$rt->send($a, 'Inc', 2);
$rt->send($a, 'Get');
$v2 = (new Protocol())->receives('Get', 'unit')->sends('Value', 'f64')->state(2)
    ->field('count', 'i64', 0)->field('half', 'f64', 8);
$rt->upgrade($a, $v2, function (Turn $t): void { // v2 cannot read Inc
    if ($t->isMigration()) { $t->setF64('half', $t->getI64('count') / 2); }
    else { $t->reply('Value', $t->getF64('half')); }
});
expect(Status::PROTOCOL, fn() => $rt->send($a, 'Inc', 1), 'only the old protocol reads Inc');
$rt->run();
check(Codec::decode('i64', $rt->recv()['payload']) === 5, 'mail before the last Inc ran on the old handler');
check(Codec::decode('f64', $rt->recv()['payload']) === 3.5, 'mail behind it ran on the new handler');
check(array_column($rt->controls(), 1) === [Status::CONTROL_UPGRADED], 'no old mail was lost');
$rt->close();

$rt = new Runtime();
$a = $rt->spawn('a', counterProto(), $counter);
$v2 = (new Protocol())->receives('Get', 'unit')->sends('Value', 'f64')->state(2);
$ran = [];
$rt->send($a, 'Inc', 5);
$rt->upgrade($a, $v2, function (Turn $t) use (&$ran): void { $ran[] = 'given up'; });
$rt->upgradeLimit($a, 60000);
expect(Status::PROTOCOL, fn() => $rt->send($a, 'Inc', 1), 'the upgrade still waits');
$rt->upgradeLimit($a, 0);
check($rt->controls() === [[$a, Status::CONTROL_ROLLED_BACK, Status::TIMEOUT]], 'given up');
expect(Status::STATE, fn() => $rt->upgradeLimit($a, 0), 'no upgrade waits');
$rt->send($a, 'Inc', 2);
$rt->send($a, 'Get');
$rt->run();
check(Codec::decode('i64', $rt->recv()['payload']) === 7, 'no mail was lost');
$rt->upgrade($a, $v2, function (Turn $t) use (&$ran): void { $ran[] = 'next'; });
$rt->run();
check($ran === ['next'], 'only the next upgrade ran');
$rt->close();

$rt = new Runtime();
$proto = fn(string $kind, int $version) => (new Protocol())->receives('Get', 'unit')->sends('Value', $kind)
    ->answers('Get', 'Value')->state($version);
$a = $rt->spawn('a', $proto('i64', 1), fn(Turn $t) => $t->reply('Value', 5));
$asked = $rt->ask($a, 'Get');
$rt->upgrade($a, $proto('f64', 2), function (Turn $t): void { if (!$t->isMigration()) { $t->reply('Value', 2.5); } });
expect(Status::PROTOCOL, fn() => $rt->ask($a, 'Get'), 'the answer of Get is changing');
$rt->run();
check($asked->poll() === ['type' => 'Value', 'value' => 5], 'the old handler answered what it was asked');
check($rt->call($a, 'Get')['value'] === 2.5, 'the new handler answers after the switch');
$rt->close();

$rt = new Runtime();
$j = $rt->abiJson($rt->spawn('counter', counterProto(), $counter));
check(str_contains($j, '"substrate":"zend"') && str_contains($j, '"guest_language":"php"'), 'actor description');
$rt->close();

// ---- merged from PR #1: echo over request/reply with structured values, lifecycle ----
$rt = new Runtime();
$e = $rt->spawn('echo', (new Protocol())->receives('Echo', 'value')->receives('Ignore', 'unit')->sends('Echoed', 'value'),
    function (Turn $t): void { if ($t->type === 'Echo') { $t->reply('Echoed', ['echoed' => $t->value()]); } });
$msg = ['z' => [1, 2.5, 'three', null, true], 'a' => new ActorRef($e), 'nested' => ['k' => new \stdClass()]];
$r = $rt->call($e, 'Echo', $msg);
check($r['type'] === 'Echoed' && Values::encode($r['value']) === Values::encode(['echoed' => $msg]), 'echo round trip');
check($r['value']['echoed']['a'] instanceof ActorRef && $r['value']['echoed']['a']->id === $e, 'actor ref survives');
check(Values::encode(['b' => 1, 'a' => 2]) === Values::encode(['a' => 2, 'b' => 1]), 'canonical');
expect(Status::NO_REPLY, fn() => $rt->call($e, 'Ignore'), 'no reply');
expect(Status::PAYLOAD, fn() => $rt->sendRaw($e, 'Echo', "\x07\x02\x00\x00\x00"), 'truncated map');
$rt->close();

$rt = new Runtime();
$p = (new Protocol())->receives('Get', 'unit')->sends('Value', 'i64')->sends('Bye', 'i64')->field('n', 'i64', 0)->onStart('i64')->onStop();
$a = $rt->spawn('life', $p, function (Turn $t): void {
    if ($t->isStart()) { $t->setI64('n', $t->value()); }
    elseif ($t->isStop()) { $t->send(Status::HOST, 'Bye', $t->getI64('n')); }
    else { $t->reply('Value', $t->getI64('n')); }
}, 4096, 0, 7);
check($rt->call($a, 'Get') === ['type' => 'Value', 'value' => 7], 'start init');
$rt->stop($a);
$rt->run();
$m = $rt->recv();
check($m['sender'] === $a && $m['type'] === 'Bye' && Codec::decode('i64', $m['payload']) === 7, 'stop farewell');
check($rt->state($a) === Status::STOPPED, 'stopped');
$rt->close();

echo "php: $passed passed, $failed failed\n";
exit($failed === 0 ? 0 : 1);
