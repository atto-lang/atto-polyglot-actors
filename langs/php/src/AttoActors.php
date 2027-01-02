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
        MAILBOX_FULL = -11, BUFFER = -12, TICKET = -13, STATE = -14, GUEST_FAULT = -15, NO_MEMORY = -16, NO_REPLY = -17,
        TIMEOUT = -18;
    public const RUNNING = 1, FAILED = 2, STOPPED = 3;
    public const CONTROL_FAILED = 1, CONTROL_STOPPED = 2, CONTROL_DEAD_LETTER = 3, CONTROL_UPGRADED = 4, CONTROL_ROLLED_BACK = 5;
    public const HOST = 0;
}

final class AttoException extends \RuntimeException
{
    public function __construct(public readonly int $status, string $what)
    {
        $name = Native::ffi()->atto_status_name($status);
        parent::__construct($what . ': ' . (is_string($name) ? $name : \FFI::string($name)));
    }
}

final class Native
{
    private static ?\FFI $ffi = null;
    /** Whether the library can run compiled Atto actors. Set by ffi(). */
    public static bool $images = false;

    public static function ffi(): \FFI
    {
        if (self::$ffi === null) {
            $lib = getenv('ATTO_ACTOR_LIB') ?: self::defaultPath();
            $core = file_get_contents(__DIR__ . '/atto_actor.ffi.h');
            try {
                self::$ffi = \FFI::cdef($core . file_get_contents(__DIR__ . '/atto_native_image.ffi.h'), $lib);
                self::$images = true;
            } catch (\FFI\Exception) { // a library without native images, as on Windows
                self::$ffi = \FFI::cdef($core, $lib);
            }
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

/** An actor id carried inside a value: an address for mail, not authority. */
final class ActorRef
{
    public function __construct(public readonly int $id) {}
}

/** Marks a PHP string as raw bytes (otherwise strings encode as UTF-8 str). */
final class Bytes
{
    public function __construct(public readonly string $data) {}
}

/**
 * Structured values ("value" kind; canonical encoding in actor.h). Mapping: null, bool,
 * int (i64), float (f64), string (str), Bytes (bytes), list array (list),
 * associative array or stdClass (map), ActorRef (actor). Decoded maps are associative
 * arrays; an empty map decodes to stdClass so it stays distinct from an empty list.
 */
final class Values
{
    public static function encode(mixed $v): string
    {
        return match (true) {
            $v === null => "\x00",
            is_bool($v) => "\x01" . ($v ? "\x01" : "\x00"),
            is_int($v) => "\x02" . pack('P', $v),
            is_float($v) => "\x03" . pack('e', $v),
            is_string($v) => "\x04" . pack('V', strlen($v)) . $v,
            $v instanceof Bytes => "\x05" . pack('V', strlen($v->data)) . $v->data,
            $v instanceof ActorRef => "\x08" . pack('P', $v->id),
            is_array($v) && array_is_list($v) && $v !== [] || $v === [] => "\x06" . pack('V', count($v)) . implode('', array_map([self::class, 'encode'], $v)),
            is_array($v) || $v instanceof \stdClass => self::encodeMap((array)$v),
            default => throw new \InvalidArgumentException('cannot encode ' . get_debug_type($v) . ' as an atto value'),
        };
    }

    private static function encodeMap(array $m): string
    {
        $pairs = $m;   // PHP turns numeric string keys into ints: compare them as strings
        uksort($pairs, static fn($x, $y): int => strcmp((string)$x, (string)$y));   // strcmp is bytewise
        $out = "\x07" . pack('V', count($pairs));
        foreach ($pairs as $k => $x) {
            $k = (string)$k;
            $out .= pack('V', strlen($k)) . $k . self::encode($x);
        }
        return $out;
    }

    /** Validates with the core, then decodes. */
    public static function decode(string $b): mixed
    {
        [$buf, $n] = Native::bytes($b);
        Native::check(Native::ffi()->atto_value_validate($buf, $n), 'value');
        $pos = 0;
        return self::read($b, $pos);
    }

    private static function read(string $b, int &$p): mixed
    {
        $tag = ord($b[$p++]);
        switch ($tag) {
            case 0: return null;
            case 1: return ord($b[$p++]) === 1;
            case 2: $v = unpack('P', $b, $p)[1]; $p += 8; return $v;
            case 3: $v = unpack('e', $b, $p)[1]; $p += 8; return $v;
            case 8: $v = new ActorRef(unpack('P', $b, $p)[1]); $p += 8; return $v;
        }
        $n = unpack('V', $b, $p)[1]; $p += 4;
        switch ($tag) {
            case 4: $v = substr($b, $p, $n); $p += $n; return $v;
            case 5: $v = new Bytes(substr($b, $p, $n)); $p += $n; return $v;
            case 6: $l = []; for ($i = 0; $i < $n; $i++) { $l[] = self::read($b, $p); } return $l;
            default:
                $m = [];
                for ($i = 0; $i < $n; $i++) {
                    $kl = unpack('V', $b, $p)[1]; $p += 4;
                    $k = substr($b, $p, $kl); $p += $kl;
                    $m[$k] = self::read($b, $p);
                }
                return $m === [] ? new \stdClass() : $m;
        }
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
            'value' => Values::encode($v),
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
            'value' => Values::decode($b),
            default => $b,
        };
    }
}

final class Protocol
{
    public readonly \FFI\CData $ptr;
    public array $receives = [], $sends = [], $fields = [];
    public ?string $startKind = null;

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

    /**
     * Declares the possible answers of a request. A reply of another type is refused, and an upgrade
     * that changes the answers lets the old handler finish the requests it was sent.
     */
    public function answers(string $request, string ...$types): self
    {
        foreach ($types as $t) {
            Native::check(Native::ffi()->atto_protocol_answers($this->ptr, $request, $t), "answers $request -> $t");
        }
        return $this;
    }

    public function state(int $version): self
    {
        Native::check(Native::ffi()->atto_protocol_state($this->ptr, $version), 'state');
        return $this;
    }

    /** First turn is a START turn carrying the spawn init (checked against $kind). */
    public function onStart(string $kind): self
    {
        Native::check(Native::ffi()->atto_protocol_on_start($this->ptr, $kind), 'on_start');
        $this->startKind = $kind;
        return $this;
    }

    /** stop() runs a final STOP turn whose sends are committed. */
    public function onStop(): self
    {
        Native::check(Native::ffi()->atto_protocol_on_stop($this->ptr), 'on_stop');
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
        if ($this->isMigration()) { $rt->beginMigration($this->self); }
        $this->protocol = $rt->protocolOf($this->self);
    }

    public function isMigration(): bool { return $this->kind === 1; }
    public function isStart(): bool { return $this->kind === 2; }
    public function isStop(): bool { return $this->kind === 3; }

    public function value(): mixed
    {
        $kind = match ($this->kind) { 1 => 'i64', 2 => $this->protocol->startKind, 3 => 'unit', default => $this->protocol->receives[$this->type] };
        return Codec::decode($kind, $this->payload);
    }

    public function send(int $to, string $type, mixed $value = null): void
    {
        [$b, $n] = Native::bytes(Codec::encode($this->protocol->sends[$type] ?? null, $value));
        Native::check(Native::ffi()->atto_turn_send($this->rt->sys, $this->t, $to, $type, $b, $n), "turn_send $type");
    }

    /** Answers an ask (at most once), or sends back to the sender for ordinary mail. */
    public function reply(string $type, mixed $value = null): void
    {
        [$b, $n] = Native::bytes(Codec::encode($this->protocol->sends[$type] ?? null, $value));
        Native::check(Native::ffi()->atto_turn_reply($this->rt->sys, $this->t, $type, $b, $n), "turn_reply $type");
    }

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

/** A one-shot reply ticket, settled exactly once by the core. */
final class Ask
{
    public function __construct(private Runtime $rt, public readonly int $id) {}

    /** @return ?array{type: ?string, value: mixed} null while pending; throws AttoException on a non-OK outcome. */
    public function poll(): ?array
    {
        $f = Native::ffi();
        $o = Native::cell('int32_t'); $tl = Native::cell('uint32_t'); $pl = Native::cell('uint32_t');
        $st = $f->atto_ask_poll($this->rt->sys, $this->id, \FFI::addr($o), null, 0, \FFI::addr($tl), null, 0, \FFI::addr($pl));
        if ($st === Status::IDLE) {
            return null;
        }
        if ($st === Status::BUFFER) {
            $tn = $tl->cdata; $pn = $pl->cdata;
            $tb = $f->new('char[' . ($tn + 1) . ']');
            $pb = $f->new('uint8_t[' . max($pn, 1) . ']');
            $kind = $f->atto_ask_kind($this->rt->sys, $this->id) ?? 'bytes'; // the actor may have been upgraded since
            Native::check($f->atto_ask_poll($this->rt->sys, $this->id, \FFI::addr($o), $tb, $tn + 1, \FFI::addr($tl), $pb, $pn, \FFI::addr($pl)), 'ask_poll');
            $type = \FFI::string($tb, $tn);
            return ['type' => $type, 'value' => Codec::decode($kind, $pn ? \FFI::string($pb, $pn) : '')];
        }
        Native::check($st, 'ask_poll');
        Native::check($o->cdata, 'ask');
        return ['type' => null, 'value' => null];
    }

    public function cancel(): void
    {
        Native::check(Native::ffi()->atto_ask_cancel($this->rt->sys, $this->id), 'ask_cancel');
    }
}

/**
 * One actor compiled by atto-source.llvm or atto-source.cranelift and linked with
 * native_image_stub.c. $sha256 (hex or 32 bytes) refuses any other file before its code
 * runs. $manifest is a file the compiler wrote next to the image: either kind gives the real
 * field names, and an .attoabi also says whether it replies. Native code is trusted: a crash in it ends this process.
 */
final class NativeImage
{
    public readonly \FFI\CData $ptr;

    public function __construct(string $path, public readonly string $actorType, ?string $sha256 = null, ?string $manifest = null)
    {
        $digest = $sha256 !== null && strlen($sha256) === 64 && ctype_xdigit($sha256) ? hex2bin($sha256) : $sha256;
        if ($digest !== null && strlen($digest) !== 32) {
            throw new \ValueError('sha256 must be 64 hex digits or 32 bytes');
        }
        foreach ([$path, $manifest] as $file) {
            if ($file !== null && !is_readable($file)) {
                throw new \RuntimeException("cannot read $file");
            }
        }
        $f = Native::ffi();
        if (!Native::$images) {
            throw new \RuntimeException('this library cannot run native images');
        }
        $out = $f->new('atto_native_image*');
        [$d] = Native::bytes($digest ?? '');
        Native::check($f->atto_native_image_load($path, $d, $actorType, \FFI::addr($out)), "loadImage $path");
        $this->ptr = $out; // from here on __destruct releases it, unless this constructor throws
        if ($manifest !== null) {
            $text = file_get_contents($manifest);
            $st = $f->atto_native_image_describe($out, $text, strlen($text));
            if ($st !== Status::OK) {
                $f->atto_native_image_release($out); // PHP runs no destructor after a failed constructor
                throw new AttoException($st, "manifest $manifest does not describe $path");
            }
        }
    }

    public function __destruct() { Native::ffi()->atto_native_image_release($this->ptr); }
}

/** What send, ask and call need to know about a compiled actor's messages. */
final class NativeKinds
{
    public function __construct(public readonly array $receives, public readonly array $sends) {}
}

final class Runtime
{
    public const ABI_MAJOR = 1;
    public readonly \FFI\CData $sys;
    /** @var array<int, array{0: ?callable, 1: Protocol|NativeKinds}> */
    private array $actors = [], $previous = [];
    private array $pending = []; // actor => [handler, protocol] that waits for its MIGRATE turn
    private bool $closed = false;
    /** Runs compiled actors. Created with the first one. */
    private ?\FFI\CData $native = null;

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
            if ($this->native !== null) {
                Native::ffi()->atto_native_host_destroy($this->native);
                $this->native = null;
            }
            Native::ffi()->atto_system_destroy($this->sys);
        }
    }

    public function __destruct() { $this->close(); }

    public function protocolOf(int $id): Protocol|NativeKinds { return $this->actors[$id][1]; }

    /** $init is the START payload when the protocol declares onStart. */
    public function spawn(string $name, Protocol $p, callable $handler, int $maxHeap = 65536, int $mailbox = 0, mixed $init = null): int
    {
        $c = Native::cell('uint64_t');
        [$ib, $in] = Native::bytes($p->startKind === null ? '' : Codec::encode($p->startKind, $init));
        Native::check(Native::ffi()->atto_actor_spawn($this->sys, $name, 'php', $p->ptr, $ib, $in, $maxHeap, $mailbox, \FFI::addr($c)), "spawn $name");
        $this->actors[$c->cdata] = [$handler, $p];
        return $c->cdata;
    }

    public function loadImage(string $path, string $actorType, ?string $sha256 = null, ?string $manifest = null): NativeImage
    {
        return new NativeImage($path, $actorType, $sha256, $manifest);
    }

    /**
     * Run a compiled actor. It takes int messages of type $message and answers with ints
     * of type $reply. An image loaded with its .attoabi file knows whether it replies; $reply
     * is then 'Reply' unless named. Without that file, leave $reply out if it never sends:
     * a call then fails with NO_REPLY instead of returning a made-up 0.
     */
    public function spawnNative(string $name, NativeImage $image, string $message = 'Message', ?string $reply = null, int $maxHeap = 65536, int $mailbox = 0): int
    {
        $f = Native::ffi();
        if ($this->native === null) {
            $host = $f->new('atto_native_host*');
            Native::check($f->atto_native_host_create($this->sys, \FFI::addr($host)), 'native_host_create');
            $this->native = $host;
        }
        $o = $f->new('atto_native_options_fields');
        $o->size = \FFI::sizeof($o);
        $o->mailbox_capacity = $mailbox;
        $o->max_heap_bytes = $maxHeap;
        $keep = []; // the C strings must outlive the call
        foreach (['message_type' => $message, 'reply_type' => $reply] as $field => $text) {
            if ($text !== null) {
                $n = strlen($text);
                $keep[$field] = $f->new('char[' . ($n + 1) . ']'); // zeroed, so it ends in NUL
                \FFI::memcpy($keep[$field], $text, $n);
                $o->$field = $f->cast('char*', $keep[$field]);
            }
        }
        $c = Native::cell('uint64_t');
        $options = $f->cast('atto_native_options*', \FFI::addr($o));
        Native::check($f->atto_native_spawn($this->native, $image->ptr, $name, $options, \FFI::addr($c)), "spawnNative $name");
        $this->actors[$c->cdata] = [null, new NativeKinds([$message => 'i64'], [$reply ?? 'Reply' => 'i64'])];
        return $c->cdata;
    }

    /**
     * Give a live compiled actor new code between two of its turns. State, mailbox and id
     * stay. Fails with STATE if no rule can convert its state, or while an earlier migration
     * still waits. A failed migration keeps the old state and code.
     */
    public function publish(int $actor, NativeImage $image): void
    {
        if (!$this->isNative($actor)) {
            throw new AttoException(Status::NO_SUCH_ACTOR, 'publish: not a native actor');
        }
        Native::check(Native::ffi()->atto_native_publish($this->native, $actor, $image->ptr), 'publish');
    }

    private function isNative(int $actor): bool { return ($this->actors[$actor][1] ?? null) instanceof NativeKinds; }

    /**
     * Hot upgrade. The old handler first finishes mail that only the old protocol can read. Then
     * $handler gets the MIGRATE turn and all later mail. Until then, a send that only one of the
     * two protocols can read throws.
     */
    public function upgrade(int $actor, Protocol $next, callable $handler): void
    {
        if ($this->isNative($actor)) {
            throw new AttoException(Status::STATE, 'upgrade: use publish for a native actor');
        }
        Native::check(Native::ffi()->atto_actor_upgrade($this->sys, $actor, $next->ptr), 'upgrade');
        $this->pending[$actor] = [$handler, $next];
    }

    /**
     * Roll a waiting upgrade back if its MIGRATE turn has not started in $waitMs from now, or at once
     * for 0. The old handler keeps all mail, and controls() reports CONTROL_ROLLED_BACK with TIMEOUT.
     * Throws STATE if no upgrade waits.
     */
    public function upgradeLimit(int $actor, int $waitMs): void
    {
        Native::check(Native::ffi()->atto_actor_upgrade_limit($this->sys, $actor, $waitMs), 'upgradeLimit');
    }

    /** @internal */
    public function beginMigration(int $actor): void
    {
        if (!isset($this->pending[$actor])) { return; }
        $this->previous[$actor] = $this->actors[$actor];
        $this->actors[$actor] = $this->pending[$actor];
        unset($this->pending[$actor]);
    }

    public function send(int $to, string $type, mixed $value = null): void
    {
        $kind = isset($this->actors[$to]) ? ($this->actors[$to][1]->receives[$type] ?? null) : null;
        $this->sendRaw($to, $type, Codec::encode($kind, $value));
    }

    /** Request with a one-shot reply ticket; see call() for the blocking form. */
    public function ask(int $to, string $type, mixed $value = null): Ask
    {
        $kind = isset($this->actors[$to]) ? ($this->actors[$to][1]->receives[$type] ?? null) : null;
        [$b, $n] = Native::bytes(Codec::encode($kind, $value));
        $k = Native::cell('uint64_t');
        Native::check(Native::ffi()->atto_ask($this->sys, $to, $type, $b, $n, \FFI::addr($k)), "ask $type");
        return new Ask($this, $k->cdata);
    }

    /** ask() then run turns until it settles. @return array{type: ?string, value: mixed} */
    public function call(int $to, string $type, mixed $value = null): array
    {
        $a = $this->ask($to, $type, $value);
        for (;;) {
            if (($r = $a->poll()) !== null) {
                return $r;
            }
            if (!$this->runOnce()) {
                throw new AttoException(Status::STATE, 'call: idle before the ask settled');
            }
        }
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
        if ($this->native !== null) {
            $st = Native::ffi()->atto_native_run_turn($this->native, $t);
            if ($st !== Status::NO_SUCH_ACTOR) { // that one means the actor is ours
                Native::check($st, 'native_run_turn');
                return true;
            }
        }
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
