<?php
// PHP binding for the atto actor host ABI (src/include/atto/actor.h), via ext-ffi (PHP >= 8.1).
// Requires ffi.enable=1 (or preload). The native library is found via ATTO_ACTOR_LIB,
// else <repo>/build/libatto_actor.{dylib,so,dll}. A handler that throws ends its turn
// with ATTO_E_GUEST_FAULT; PHP exceptions never unwind into C.
declare(strict_types=1);

namespace Atto\Actors;

final class Status
{
    public const OK = 0, IDLE = 1, INVALID_ARG = -1, ABI_MISMATCH = -2, NO_SUCH_ACTOR = -3, STALE = -4,
        NOT_IN_TURN = -5, PROTOCOL = -6, PAYLOAD = -7, BUDGET = -8, ADMISSION = -9, BOUNDS = -10,
        MAILBOX_FULL = -11, BUFFER = -12, TICKET = -13, STATE = -14, GUEST_FAULT = -15, NO_MEMORY = -16;
    public const RUNNING = 1, FAILED = 2, STOPPED = 3;
    public const CONTROL_FAILED = 1, CONTROL_STOPPED = 2, CONTROL_DEAD_LETTER = 3, CONTROL_UPGRADED = 4, CONTROL_ROLLED_BACK = 5;
    public const HOST = 0;
}

final class AttoException extends \RuntimeException
{
    public function __construct(public readonly int $status, string $what)
    {
        parent::__construct($what . ': ' . \FFI::string(Native::ffi()->atto_status_name($status)));
    }
}

final class Native
{
    private static ?\FFI $ffi = null;

    public static function ffi(): \FFI
    {
        if (self::$ffi === null) {
            $lib = getenv('ATTO_ACTOR_LIB') ?: self::defaultPath();
            self::$ffi = \FFI::cdef(file_get_contents(__DIR__ . '/atto_actor.ffi.h'), $lib);
        }
        return self::$ffi;
    }

    private static function defaultPath(): string
    {
        $name = PHP_OS_FAMILY === 'Darwin' ? 'libatto_actor.dylib' : (PHP_OS_FAMILY === 'Windows' ? 'atto_actor.dll' : 'libatto_actor.so');
        return dirname(__DIR__, 3) . '/build/' . $name;
    }

    public static function check(int $st, string $what): void
    {
        if ($st !== Status::OK) {
            throw new AttoException($st, $what);
        }
    }

    /** @return array{0: ?\FFI\CData, 1: int} uint8_t buffer copy of $bytes, or [null, 0]. */
    public static function bytes(string $bytes): array
    {
        $n = strlen($bytes);
        if ($n === 0) {
            return [null, 0];
        }
        $buf = self::ffi()->new("uint8_t[$n]");
        \FFI::memcpy($buf, $bytes, $n);
        return [$buf, $n];
    }

    public static function cell(string $type): \FFI\CData
    {
        return self::ffi()->new($type);
    }
}

/** Canonical v1 scalar interchange: little-endian; bool is exactly 0/1. */
final class Codec
{
    public static function encode(?string $kind, mixed $v): string
    {
        return match ($kind) {
            null => (string)($v ?? ''),          // undeclared: the core rejects it
            'unit' => '',
            'bool' => $v ? "\x01" : "\x00",
            'i64' => pack('P', (int)$v),         // 64-bit little-endian, two's complement
            'f64' => pack('e', (float)$v),
            'utf8', 'bytes' => (string)$v,
            default => throw new AttoException(Status::INVALID_ARG, "kind $kind"),
        };
    }

    public static function decode(string $kind, string $b): mixed
    {
        return match ($kind) {
            'unit' => null,
            'bool' => $b === "\x01",
            'i64' => unpack('P', $b)[1],         // PHP ints are signed 64-bit: wraps to negative
            'f64' => unpack('e', $b)[1],
            default => $b,
        };
    }
}

final class Protocol
{
    public readonly \FFI\CData $ptr;
    public array $receives = [], $sends = [], $fields = [];

    public function __construct()
    {
        $out = Native::ffi()->new('atto_protocol*');
        Native::check(Native::ffi()->atto_protocol_create(\FFI::addr($out)), 'protocol_create');
        $this->ptr = $out;
    }

    public function __destruct()
    {
        Native::ffi()->atto_protocol_destroy($this->ptr);
    }

    public function receives(string $type, string $kind): self
    {
        Native::check(Native::ffi()->atto_protocol_receives($this->ptr, $type, $kind), "receives $type");
        $this->receives[$type] = $kind;
        return $this;
    }

    public function sends(string $type, string $kind): self
    {
        Native::check(Native::ffi()->atto_protocol_sends($this->ptr, $type, $kind), "sends $type");
        $this->sends[$type] = $kind;
        return $this;
    }

    public function state(int $version): self
    {
        Native::check(Native::ffi()->atto_protocol_state($this->ptr, $version), 'state');
        return $this;
    }

    public function field(string $name, string $kind, int $offset): self
    {
        Native::check(Native::ffi()->atto_protocol_field($this->ptr, $name, $kind, $offset), "field $name");
        $this->fields[$name] = $offset;
        return $this;
    }
}

/** One turn of one actor; valid only inside its handler. */
final class Turn
{
    public readonly int $self, $sender, $kind;
    public readonly string $type, $payload;
    public readonly Protocol $protocol;

    public function __construct(private Runtime $rt, private int $t)
    {
        $f = Native::ffi();
        $a = Native::cell('uint64_t'); $s = Native::cell('uint64_t'); $k = Native::cell('int32_t');
        Native::check($f->atto_turn_info($rt->sys, $t, \FFI::addr($a), \FFI::addr($s), \FFI::addr($k)), 'turn_info');
        $this->self = $a->cdata; $this->sender = $s->cdata; $this->kind = $k->cdata;
        $tl = Native::cell('uint32_t'); $pl = Native::cell('uint32_t');
        Native::check($f->atto_turn_message($rt->sys, $t, null, 0, \FFI::addr($tl), null, 0, \FFI::addr($pl)), 'turn_message');
        $tn = $tl->cdata; $pn = $pl->cdata;
        $tb = $f->new('char[' . ($tn + 1) . ']');
        $pb = $f->new('uint8_t[' . max($pn, 1) . ']');
        Native::check($f->atto_turn_message($rt->sys, $t, $tb, $tn + 1, \FFI::addr($tl), $pb, $pn, \FFI::addr($pl)), 'turn_message');
        $this->type = \FFI::string($tb, $tn);
        $this->payload = $pn ? \FFI::string($pb, $pn) : '';
        $this->protocol = $rt->protocolOf($this->self);
    }

    public function isMigration(): bool { return $this->kind === 1; }

    public function value(): mixed
    {
        return Codec::decode($this->isMigration() ? 'i64' : $this->protocol->receives[$this->type], $this->payload);
    }

    public function send(int $to, string $type, mixed $value = null): void
    {
        [$b, $n] = Native::bytes(Codec::encode($this->protocol->sends[$type] ?? null, $value));
        Native::check(Native::ffi()->atto_turn_send($this->rt->sys, $this->t, $to, $type, $b, $n), "turn_send $type");
    }

    public function reply(string $type, mixed $value = null): void { $this->send($this->sender, $type, $value); }

    private function off(string $field): int
    {
        return $this->protocol->fields[$field] ?? throw new AttoException(Status::INVALID_ARG, "no field $field");
    }

    public function getI64(string $f): int
    {
        $c = Native::cell('int64_t');
        Native::check(Native::ffi()->atto_heap_get_i64($this->rt->sys, $this->t, $this->off($f), \FFI::addr($c)), 'heap_get_i64');
        return $c->cdata;
    }

    public function setI64(string $f, int $v): void
    {
        Native::check(Native::ffi()->atto_heap_set_i64($this->rt->sys, $this->t, $this->off($f), $v), 'heap_set_i64');
    }

    public function getF64(string $f): float
    {
        $c = Native::cell('double');
        Native::check(Native::ffi()->atto_heap_get_f64($this->rt->sys, $this->t, $this->off($f), \FFI::addr($c)), 'heap_get_f64');
        return $c->cdata;
    }

    public function setF64(string $f, float $v): void
    {
        Native::check(Native::ffi()->atto_heap_set_f64($this->rt->sys, $this->t, $this->off($f), $v), 'heap_set_f64');
    }

    public function getBool(string $f): bool
    {
        $c = Native::cell('uint8_t');
        Native::check(Native::ffi()->atto_heap_get_bool($this->rt->sys, $this->t, $this->off($f), \FFI::addr($c)), 'heap_get_bool');
        return $c->cdata === 1;
    }

    public function setBool(string $f, bool $v): void
    {
        Native::check(Native::ffi()->atto_heap_set_bool($this->rt->sys, $this->t, $this->off($f), $v ? 1 : 0), 'heap_set_bool');
    }

    public function ticket(): Ticket
    {
        $c = Native::cell('uint64_t');
        Native::check(Native::ffi()->atto_turn_ticket($this->rt->sys, $this->t, \FFI::addr($c)), 'turn_ticket');
        return new Ticket($this->rt, $c->cdata, $this->protocol);
    }
}

final class Ticket
{
    public function __construct(private Runtime $rt, public readonly int $id, private Protocol $protocol) {}

    public function wake(string $type, mixed $value = null): void
    {
        [$b, $n] = Native::bytes(Codec::encode($this->protocol->receives[$type] ?? null, $value));
        Native::check(Native::ffi()->atto_wake($this->rt->sys, $this->id, $type, $b, $n), "wake $type");
    }

    public function cancel(): void
    {
        Native::check(Native::ffi()->atto_ticket_cancel($this->rt->sys, $this->id), 'ticket_cancel');
    }
}

final class Runtime
{
    public const ABI_MAJOR = 1;
    public readonly \FFI\CData $sys;
    /** @var array<int, array{0: callable, 1: Protocol}> */
    private array $actors = [], $previous = [];
    private bool $closed = false;

    public function __construct(string $substrate = 'zend', int $tenantBudget = 64 << 20)
    {
        $out = Native::ffi()->new('atto_system*');
        Native::check(Native::ffi()->atto_system_create(self::ABI_MAJOR, $substrate, $tenantBudget, \FFI::addr($out)), 'system_create');
        $this->sys = $out;
    }

    public function close(): void
    {
        if (!$this->closed) {
            $this->closed = true;
            Native::ffi()->atto_system_destroy($this->sys);
        }
    }

    public function __destruct() { $this->close(); }

    public function protocolOf(int $id): Protocol { return $this->actors[$id][1]; }

    public function spawn(string $name, Protocol $p, callable $handler, int $maxHeap = 65536, int $mailbox = 0): int
    {
        $c = Native::cell('uint64_t');
        Native::check(Native::ffi()->atto_actor_spawn($this->sys, $name, 'php', $p->ptr, $maxHeap, $mailbox, \FFI::addr($c)), "spawn $name");
        $this->actors[$c->cdata] = [$handler, $p];
        return $c->cdata;
    }

    public function upgrade(int $actor, Protocol $next, callable $handler): void
    {
        Native::check(Native::ffi()->atto_actor_upgrade($this->sys, $actor, $next->ptr), 'upgrade');
        $this->previous[$actor] = $this->actors[$actor];
        $this->actors[$actor] = [$handler, $next];
    }

    public function send(int $to, string $type, mixed $value = null): void
    {
        $kind = isset($this->actors[$to]) ? ($this->actors[$to][1]->receives[$type] ?? null) : null;
        $this->sendRaw($to, $type, Codec::encode($kind, $value));
    }

    public function sendRaw(int $to, string $type, string $bytes): void
    {
        [$b, $n] = Native::bytes($bytes);
        Native::check(Native::ffi()->atto_send($this->sys, $to, $type, $b, $n), "send $type");
    }

    public function stop(int $actor): void { Native::check(Native::ffi()->atto_actor_stop($this->sys, $actor), 'stop'); }

    public function state(int $actor): int
    {
        $c = Native::cell('int32_t');
        Native::check(Native::ffi()->atto_actor_state($this->sys, $actor, \FFI::addr($c)), 'state');
        return $c->cdata;
    }

    public function runOnce(): bool
    {
        $c = Native::cell('uint64_t');
        $st = Native::ffi()->atto_next_turn($this->sys, \FFI::addr($c));
        if ($st === Status::IDLE) {
            return false;
        }
        Native::check($st, 'next_turn');
        $t = $c->cdata;
        $outcome = Status::OK; $actor = null; $migrating = false;
        try {
            $turn = new Turn($this, $t);
            $actor = $turn->self; $migrating = $turn->isMigration();
            ($this->actors[$actor][0])($turn);
        } catch (\Throwable) {
            $outcome = Status::GUEST_FAULT;
        }
        Native::check(Native::ffi()->atto_turn_end($this->sys, $t, $outcome), 'turn_end');
        if ($migrating && isset($this->previous[$actor])) {
            if ($outcome !== Status::OK) {
                $this->actors[$actor] = $this->previous[$actor];
            }
            unset($this->previous[$actor]);
        }
        return true;
    }

    public function run(): int
    {
        $n = 0;
        while ($this->runOnce()) {
            $n++;
        }
        return $n;
    }

    /** @return ?array{sender: int, type: string, payload: string} */
    public function recv(): ?array
    {
        $f = Native::ffi();
        $s = Native::cell('uint64_t'); $tl = Native::cell('uint32_t'); $pl = Native::cell('uint32_t');
        $st = $f->atto_host_recv($this->sys, \FFI::addr($s), null, 0, \FFI::addr($tl), null, 0, \FFI::addr($pl));
        if ($st === Status::IDLE) {
            return null;
        }
        if ($st !== Status::BUFFER) {
            Native::check($st, 'host_recv');
        }
        $tn = $tl->cdata; $pn = $pl->cdata;
        $tb = $f->new('char[' . ($tn + 1) . ']');
        $pb = $f->new('uint8_t[' . max($pn, 1) . ']');
        Native::check($f->atto_host_recv($this->sys, \FFI::addr($s), $tb, $tn + 1, \FFI::addr($tl), $pb, $pn, \FFI::addr($pl)), 'host_recv');
        return ['sender' => $s->cdata, 'type' => \FFI::string($tb, $tn), 'payload' => $pn ? \FFI::string($pb, $pn) : ''];
    }

    /** @return list<array{0: int, 1: int, 2: int}> */
    public function controls(): array
    {
        $out = [];
        $a = Native::cell('uint64_t'); $k = Native::cell('int32_t'); $d = Native::cell('int32_t');
        while (Native::ffi()->atto_next_control($this->sys, \FFI::addr($a), \FFI::addr($k), \FFI::addr($d)) === Status::OK) {
            $out[] = [$a->cdata, $k->cdata, $d->cdata];
        }
        return $out;
    }

    /** @return array{reserved: int, committed: int, live: int} */
    public function stats(): array
    {
        $r = Native::cell('uint64_t'); $c = Native::cell('uint64_t'); $n = Native::cell('uint32_t');
        Native::check(Native::ffi()->atto_system_stats($this->sys, \FFI::addr($r), \FFI::addr($c), \FFI::addr($n)), 'stats');
        return ['reserved' => $r->cdata, 'committed' => $c->cdata, 'live' => $n->cdata];
    }

    public function abiJson(int $actor): string
    {
        $f = Native::ffi();
        $n = Native::cell('uint32_t');
        $st = $f->atto_actor_abi_json($this->sys, $actor, null, 0, \FFI::addr($n));
        if ($st !== Status::BUFFER) {
            Native::check($st, 'abi_json');
        }
        $len = $n->cdata;
        $b = $f->new('char[' . ($len + 1) . ']');
        Native::check($f->atto_actor_abi_json($this->sys, $actor, $b, $len + 1, \FFI::addr($n)), 'abi_json');
        return \FFI::string($b, $len);
    }
}
