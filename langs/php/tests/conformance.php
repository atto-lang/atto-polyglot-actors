<?php
// Conformance scenario for the PHP binding (mirrors src/tests/test_core.c).
// Run: php -d ffi.enable=1 tests/conformance.php
declare(strict_types=1);

require __DIR__ . '/../src/AttoActors.php';

use Atto\Actors\{AttoException, Codec, Protocol, Runtime, Status, Turn};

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
while (($m = $rt->recv()) !== null) { $got[$m['sender']] = Codec::decode('i64', $m['payload']); }
check($got === [$a => 42, $b => 1000], 'round trip + isolation');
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
$j = $rt->abiJson($rt->spawn('counter', counterProto(), $counter));
check(str_contains($j, '"substrate":"zend"') && str_contains($j, '"guest_language":"php"'), 'attoabi');
$rt->close();

echo "php: $passed passed, $failed failed\n";
exit($failed === 0 ? 0 : 1);
