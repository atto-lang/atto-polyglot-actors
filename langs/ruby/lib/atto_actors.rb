# frozen_string_literal: true

# Ruby binding for the atto actor host ABI (src/include/atto/actor.h).
# Uses Fiddle (stdlib): no compilation step. The native library is found via
# ENV["ATTO_ACTOR_LIB"], else <repo>/build/libatto_actor.{dylib,so,dll}.
# A handler that raises ends its turn with ATTO_E_GUEST_FAULT; Ruby exceptions
# never unwind into C.
require "fiddle"

module AttoActors
  ABI_MAJOR = 1
  STATUS = {
    0 => :ATTO_OK, 1 => :ATTO_IDLE, -1 => :ATTO_E_INVALID_ARG, -2 => :ATTO_E_ABI_MISMATCH,
    -3 => :ATTO_E_NO_SUCH_ACTOR, -4 => :ATTO_E_STALE, -5 => :ATTO_E_NOT_IN_TURN,
    -6 => :ATTO_E_PROTOCOL, -7 => :ATTO_E_PAYLOAD, -8 => :ATTO_E_BUDGET, -9 => :ATTO_E_ADMISSION,
    -10 => :ATTO_E_BOUNDS, -11 => :ATTO_E_MAILBOX_FULL, -12 => :ATTO_E_BUFFER, -13 => :ATTO_E_TICKET,
    -14 => :ATTO_E_STATE, -15 => :ATTO_E_GUEST_FAULT, -16 => :ATTO_E_NO_MEMORY, -17 => :ATTO_E_NO_REPLY,
    -18 => :ATTO_E_TIMEOUT
  }.freeze
  S = STATUS.invert.freeze
  HOST = 0
  RUNNING, FAILED, STOPPED = 1, 2, 3
  CONTROL = { failed: 1, stopped: 2, dead_letter: 3, upgraded: 4, rolled_back: 5 }.freeze

  class AttoError < StandardError
    attr_reader :status
    def initialize(status, what)
      @status = status
      super("#{what}: #{STATUS.fetch(status, status)}")
    end
  end

  module Native
    ext = RbConfig::CONFIG["host_os"] =~ /darwin/ ? "dylib" : (Gem.win_platform? ? "dll" : "so")
    name = ext == "dll" ? "atto_actor.dll" : "libatto_actor.#{ext}"
    LIB = Fiddle.dlopen(ENV["ATTO_ACTOR_LIB"] || File.expand_path("../../../build/#{name}", __dir__))

    I32 = Fiddle::TYPE_INT            # int32_t on every supported ABI
    U32 = -Fiddle::TYPE_INT
    U64 = -Fiddle::TYPE_LONG_LONG
    I64 = Fiddle::TYPE_LONG_LONG
    U8 = -Fiddle::TYPE_CHAR
    P = Fiddle::TYPE_VOIDP
    F64 = Fiddle::TYPE_DOUBLE
    VOID = Fiddle::TYPE_VOID

    SIGS = {
      atto_abi_version: [[], U32],
      atto_system_create: [[U32, P, U64, P], I32],
      atto_system_destroy: [[P], VOID],
      atto_system_stats: [[P, P, P, P], I32],
      atto_protocol_create: [[P], I32],
      atto_protocol_destroy: [[P], VOID],
      atto_protocol_receives: [[P, P, P], I32],
      atto_protocol_sends: [[P, P, P], I32],
      atto_protocol_answers: [[P, P, P], I32],
      atto_protocol_state: [[P, U32], I32],
      atto_protocol_field: [[P, P, P, U32], I32],
      atto_actor_spawn: [[P, P, P, P, P, U32, U64, U32, P], I32],
      atto_protocol_on_start: [[P, P], I32],
      atto_protocol_on_stop: [[P], I32],
      atto_value_validate: [[P, U32], I32],
      atto_ask: [[P, U64, P, P, U32, P], I32],
      atto_ask_poll: [[P, U64, P, P, U32, P, P, U32, P], I32],
      atto_ask_kind: [[P, U64], P],
      atto_ask_cancel: [[P, U64], I32],
      atto_turn_reply: [[P, U64, P, P, U32], I32],
      atto_actor_stop: [[P, U64], I32],
      atto_actor_state: [[P, U64, P], I32],
      atto_actor_upgrade: [[P, U64, P], I32],
      atto_actor_upgrade_limit: [[P, U64, I64], I32],
      atto_actor_abi_json: [[P, U64, P, U32, P], I32],
      atto_send: [[P, U64, P, P, U32], I32],
      atto_next_turn: [[P, P], I32],
      atto_turn_info: [[P, U64, P, P, P], I32],
      atto_turn_message: [[P, U64, P, U32, P, P, U32, P], I32],
      atto_turn_send: [[P, U64, U64, P, P, U32], I32],
      atto_turn_end: [[P, U64, I32], I32],
      atto_host_recv: [[P, P, P, U32, P, P, U32, P], I32],
      atto_next_control: [[P, P, P, P], I32],
      atto_heap_alloc: [[P, U64, U32, P], I32],
      atto_heap_read: [[P, U64, U32, P, U32], I32],
      atto_heap_write: [[P, U64, U32, P, U32], I32],
      atto_heap_get_i64: [[P, U64, U32, P], I32],
      atto_heap_set_i64: [[P, U64, U32, I64], I32],
      atto_heap_get_f64: [[P, U64, U32, P], I32],
      atto_heap_set_f64: [[P, U64, U32, F64], I32],
      atto_heap_get_bool: [[P, U64, U32, P], I32],
      atto_heap_set_bool: [[P, U64, U32, U8], I32],
      atto_turn_ticket: [[P, U64, P], I32],
      atto_wake: [[P, U64, P, P, U32], I32],
      atto_ticket_cancel: [[P, U64], I32]
    }.freeze

    # Compiled Atto actors (atto/native_image.h). POSIX only, so a library may lack them.
    IMAGE_SIGS = {
      atto_native_image_load: [[P, P, P, P], I32],
      atto_native_image_release: [[P], VOID],
      atto_native_image_describe: [[P, P, U32], I32],
      atto_native_host_create: [[P, P], I32],
      atto_native_host_destroy: [[P], VOID],
      atto_native_spawn: [[P, P, P, P, P], I32],
      atto_native_publish: [[P, U64, P], I32],
      atto_native_run_turn: [[P, U64], I32]
    }.freeze
    IMAGES = begin
      LIB["atto_native_image_load"] && true
    rescue Fiddle::DLError
      false
    end

    FNS = (IMAGES ? SIGS.merge(IMAGE_SIGS) : SIGS).to_h { |name, (args, ret)| [name, Fiddle::Function.new(LIB[name.to_s], args, ret)] }

    def self.call(name, *args)
      FNS.fetch(name).call(*args)
    end

    def self.check(status, what)
      raise AttoError.new(status, what) unless status.zero?
    end

    # Out-parameter cells.
    def self.cell(bytes = 8)
      p = Fiddle::Pointer.malloc(bytes)
      p[0, bytes] = "\0" * bytes
      p
    end
    def self.u64(c)
      c[0, 8].unpack1("Q<")
    end
    def self.i32(c)
      c[0, 4].unpack1("l<")
    end
    def self.u32(c)
      c[0, 4].unpack1("L<")
    end

    # Fiddle passes a Ruby String as a pointer to its bytes (nil -> NULL).
    def self.bytes(s)
      s.nil? || s.empty? ? nil : s.b
    end
  end

  # Structured values ("value" kind; canonical encoding in actor.h).
  # Ruby mapping: nil, true/false, Integer <-> i64, Float <-> f64, String (UTF-8) <-> str,
  # String (BINARY) <-> bytes, Array <-> list, Hash (string keys) <-> map, ActorRef <-> actor.
  ActorRef = Struct.new(:id)

  module Value
    module_function

    def encode(v, out = "".b)
      case v
      when nil then out << "\x00".b
      when true then out << "\x01\x01".b
      when false then out << "\x01\x00".b
      when ActorRef then out << "\x08".b << [v.id].pack("Q<")
      when Integer
        raise RangeError, "#{v} does not fit i64" unless v.between?(-2**63, 2**63 - 1)
        out << "\x02".b << [v].pack("q<")
      when Float then out << "\x03".b << [v].pack("E")
      when String
        if v.encoding == Encoding::BINARY then out << "\x05".b << [v.bytesize].pack("L<") << v
        else
          b = v.encode("UTF-8").b
          out << "\x04".b << [b.bytesize].pack("L<") << b
        end
      when Symbol then encode(v.to_s, out)
      when Array
        out << "\x06".b << [v.size].pack("L<")
        v.each { |x| encode(x, out) }
      when Hash
        pairs = v.map { |k, x| [k.to_s.encode("UTF-8").b, x] }.sort_by(&:first)
        out << "\x07".b << [pairs.size].pack("L<")
        pairs.each { |k, x| (out << [k.bytesize].pack("L<") << k) && encode(x, out) }
      else raise TypeError, "cannot encode #{v.class} as an atto value"
      end
      out
    end

    def decode(bytes)
      b = bytes.b
      d = Native.bytes(b)
      Native.check(Native.call(:atto_value_validate, d, d ? d.bytesize : 0), "value") # the core validates
      pos = 0
      read = lambda do
        tag = b.getbyte(pos)
        pos += 1
        case tag
        when 0 then nil
        when 1 then (pos += 1) && b.getbyte(pos - 1) == 1
        when 2, 3, 8
          raw = b.byteslice(pos, 8)
          pos += 8
          { 2 => -> { raw.unpack1("q<") }, 3 => -> { raw.unpack1("E") }, 8 => -> { ActorRef.new(raw.unpack1("Q<")) } }[tag].call
        else
          n = b.byteslice(pos, 4).unpack1("L<")
          pos += 4
          case tag
          when 4, 5
            raw = b.byteslice(pos, n)
            pos += n
            tag == 4 ? raw.force_encoding("UTF-8") : raw
          when 6 then Array.new(n) { read.call }
          else
            n.times.each_with_object({}) do |_, h|
              kl = b.byteslice(pos, 4).unpack1("L<")
              pos += 4
              k = b.byteslice(pos, kl).force_encoding("UTF-8")
              pos += kl
              h[k] = read.call
            end
          end
        end
      end
      read.call
    end
  end

  # Canonical scalar codecs (ffi-boundary v1).
  CODEC = {
    "unit" => [->(_ = nil) { "".b }, ->(_) { nil }],
    "bool" => [->(v) { v ? "\x01".b : "\x00".b }, ->(b) { b == "\x01".b }],
    "i64" => [->(v) { [v].pack("q<") }, ->(b) { b.unpack1("q<") }],
    "f64" => [->(v) { [v].pack("E") }, ->(b) { b.unpack1("E") }],
    "utf8" => [->(v) { v.to_s.encode("UTF-8").b }, ->(b) { b.dup.force_encoding("UTF-8") }],
    "bytes" => [->(v) { v.to_s.b }, ->(b) { b }],
    "value" => [->(v) { Value.encode(v) }, ->(b) { Value.decode(b) }]
  }.freeze

  # Undeclared types pass raw bytes through so the core is what rejects them.
  def self.encode(kind, value)
    kind ? CODEC.fetch(kind)[0].call(value) : value.to_s.b
  end

  def self.decode(kind, bytes)
    CODEC.fetch(kind)[1].call(bytes)
  end

  class Protocol
    attr_reader :ptr, :receives_kinds, :sends_kinds, :fields, :start_kind

    def initialize(receives: {}, sends: {}, state_version: 1, fields: {}, on_start: nil, on_stop: false, answers: {})
      c = Native.cell
      Native.check(Native.call(:atto_protocol_create, c), "protocol_create")
      @ptr = Fiddle::Pointer.new(Native.u64(c))
      ObjectSpace.define_finalizer(self, self.class.release(@ptr.to_i))
      @receives_kinds, @sends_kinds, @fields = {}, {}, {}
      receives.each { |t, k| receive(t.to_s, k.to_s) }
      sends.each { |t, k| send_type(t.to_s, k.to_s) }
      answers.each { |request, types| answer(request.to_s, *Array(types).map(&:to_s)) }
      Native.check(Native.call(:atto_protocol_state, @ptr, state_version), "state")
      fields.each { |n, (k, off)| field(n.to_s, k.to_s, off) }
      start(on_start.to_s) if on_start
      stop_turn if on_stop
    end

    # First turn is a START turn carrying the spawn init (checked against kind).
    def start(kind)
      Native.check(Native.call(:atto_protocol_on_start, @ptr, kind), "on_start")
      @start_kind = kind
      self
    end

    # stop runs a final STOP turn whose sends are committed.
    def stop_turn
      Native.check(Native.call(:atto_protocol_on_stop, @ptr), "on_stop")
      self
    end

    def self.release(addr)
      proc { Native.call(:atto_protocol_destroy, Fiddle::Pointer.new(addr)) }
    end

    def receive(type, kind)
      Native.check(Native.call(:atto_protocol_receives, @ptr, type, kind), "receives #{type}")
      @receives_kinds[type] = kind
      self
    end

    def send_type(type, kind)
      Native.check(Native.call(:atto_protocol_sends, @ptr, type, kind), "sends #{type}")
      @sends_kinds[type] = kind
      self
    end

    # Declares the possible answers of a request. A reply of another type is refused, and an
    # upgrade that changes the answers lets the old handler finish the requests it was sent.
    def answer(request, *types)
      types.each { |t| Native.check(Native.call(:atto_protocol_answers, @ptr, request, t), "answers #{request} -> #{t}") }
      self
    end

    def field(name, kind, offset)
      Native.check(Native.call(:atto_protocol_field, @ptr, name, kind, offset), "field #{name}")
      @fields[name] = [kind, offset]
      self
    end
  end

  # One turn of one actor; valid only inside its handler.
  class Turn
    attr_reader :self_id, :sender, :kind, :type, :payload, :protocol

    def initialize(rt, id)
      @rt, @s, @t = rt, rt.sys, id
      a, snd, k = Native.cell, Native.cell, Native.cell
      Native.check(Native.call(:atto_turn_info, @s, id, a, snd, k), "turn_info")
      @self_id, @sender, @kind = Native.u64(a), Native.u64(snd), Native.i32(k)
      tl, pl = Native.cell, Native.cell
      Native.check(Native.call(:atto_turn_message, @s, id, nil, 0, tl, nil, 0, pl), "turn_message")
      tb = Native.cell(Native.u32(tl) + 1)
      pb = Native.cell([Native.u32(pl), 1].max)
      Native.check(Native.call(:atto_turn_message, @s, id, tb, Native.u32(tl) + 1, tl, pb, Native.u32(pl), pl),
                   "turn_message")
      @type = tb[0, Native.u32(tl)]
      @payload = pb[0, Native.u32(pl)]
      rt.begin_migration(@self_id) if migration?
      @protocol = rt.protocol_of(@self_id)
    end

    def migration?
      @kind == 1
    end

    def start?
      @kind == 2
    end

    def stop?
      @kind == 3
    end

    def value
      kind = [nil, "i64", @protocol.start_kind, "unit"][@kind] || @protocol.receives_kinds.fetch(@type)
      AttoActors.decode(kind, @payload)
    end

    def send_to(to, type, value = nil)
      data = Native.bytes(AttoActors.encode(@protocol.sends_kinds[type], value))
      Native.check(Native.call(:atto_turn_send, @s, @t, to, type, data, data ? data.bytesize : 0), "turn_send #{type}")
    end

    # Answers an ask (at most once), or sends back to the sender for ordinary mail.
    def reply(type, value = nil)
      data = Native.bytes(AttoActors.encode(@protocol.sends_kinds[type], value))
      Native.check(Native.call(:atto_turn_reply, @s, @t, type, data, data ? data.bytesize : 0), "turn_reply #{type}")
    end

    def get_i64(where)
      heap_get(:atto_heap_get_i64, where).unpack1("q<")
    end

    def set_i64(where, v)
      Native.check(Native.call(:atto_heap_set_i64, @s, @t, off(where), v), "heap_set_i64")
    end

    def get_f64(where)
      heap_get(:atto_heap_get_f64, where).unpack1("E")
    end

    def set_f64(where, v)
      Native.check(Native.call(:atto_heap_set_f64, @s, @t, off(where), v.to_f), "heap_set_f64")
    end

    def get_bool(where)
      heap_get(:atto_heap_get_bool, where).getbyte(0) == 1
    end

    def set_bool(where, v)
      Native.check(Native.call(:atto_heap_set_bool, @s, @t, off(where), v ? 1 : 0), "heap_set_bool")
    end

    def alloc(size)
      o = Native.cell
      Native.check(Native.call(:atto_heap_alloc, @s, @t, size, o), "heap_alloc")
      Native.u32(o)
    end

    def read(offset, len)
      b = Native.cell([len, 1].max)
      Native.check(Native.call(:atto_heap_read, @s, @t, offset, b, len), "heap_read")
      b[0, len]
    end

    def write(offset, data)
      d = Native.bytes(data)
      Native.check(Native.call(:atto_heap_write, @s, @t, offset, d, d ? d.bytesize : 0), "heap_write")
    end

    def ticket
      c = Native.cell
      Native.check(Native.call(:atto_turn_ticket, @s, @t, c), "turn_ticket")
      Ticket.new(@s, Native.u64(c), @protocol)
    end

    private

    def off(where)
      where.is_a?(Integer) ? where : @protocol.fields.fetch(where.to_s)[1]
    end

    def heap_get(fn, where)
      c = Native.cell
      Native.check(Native.call(fn, @s, @t, off(where), c), fn.to_s)
      c[0, 8]
    end
  end

  class Ticket
    attr_reader :id

    def initialize(sys, id, protocol)
      @s, @id, @protocol = sys, id, protocol
    end

    def wake(type, value = nil)
      d = Native.bytes(AttoActors.encode(@protocol.receives_kinds[type], value))
      Native.check(Native.call(:atto_wake, @s, @id, type, d, d ? d.bytesize : 0), "wake #{type}")
    end

    def cancel
      Native.check(Native.call(:atto_ticket_cancel, @s, @id), "ticket_cancel")
    end
  end

  class Ask
    attr_reader :id

    def initialize(rt, id)
      @rt, @id = rt, id
    end

    # nil while pending; [type, value] once replied; raises AttoError otherwise.
    def poll
      s = @rt.sys
      o, tl, pl = Native.cell, Native.cell, Native.cell
      st = Native.call(:atto_ask_poll, s, @id, o, nil, 0, tl, nil, 0, pl)
      return nil if st == S[:ATTO_IDLE]
      if st == S[:ATTO_E_BUFFER]
        tb, pb = Native.cell(Native.u32(tl) + 1), Native.cell([Native.u32(pl), 1].max)
        kind = Native.call(:atto_ask_kind, s, @id) # the actor may have been upgraded since
        kind = kind.null? ? "bytes" : kind.to_s
        Native.check(Native.call(:atto_ask_poll, s, @id, o, tb, Native.u32(tl) + 1, tl, pb, Native.u32(pl), pl), "ask_poll")
        type = tb[0, Native.u32(tl)]
        return [type, AttoActors.decode(kind, pb[0, Native.u32(pl)])]
      end
      Native.check(st, "ask_poll")
      Native.check(Native.i32(o), "ask")
      [nil, nil]
    end

    def cancel
      Native.check(Native.call(:atto_ask_cancel, @rt.sys, @id), "ask_cancel")
    end
  end

  # One actor compiled by atto-source.llvm or atto-source.cranelift and linked with
  # native_image_stub.c. sha256 (hex or 32 bytes) refuses any other file before its
  # code runs. manifest is a file the compiler wrote next to the image: either kind
  # gives the real field names, and an .attoabi also says whether it replies. Native code is trusted: a crash in it ends this process.
  class NativeImage
    attr_reader :ptr, :actor_type

    def initialize(path, actor_type, sha256: nil, manifest: nil)
      raise NotImplementedError, "this library cannot run native images" unless Native::IMAGES

      digest = sha256 && (sha256.bytesize == 64 ? [sha256].pack("H*") : sha256.b)
      raise ArgumentError, "sha256 must be 64 hex digits or 32 bytes" if digest && digest.bytesize != 32

      File.open(path, "rb").close # a missing file is Ruby's error to raise
      c = Native.cell
      Native.check(Native.call(:atto_native_image_load, path.to_s, digest, actor_type, c), "load_image #{path}")
      @ptr = Fiddle::Pointer.new(Native.u64(c))
      @actor_type = actor_type
      ObjectSpace.define_finalizer(self, self.class.release(@ptr.to_i))
      return unless manifest

      text = File.binread(manifest)
      Native.check(Native.call(:atto_native_image_describe, @ptr, text, text.bytesize),
                   "manifest #{manifest} does not describe #{path}")
    end

    def self.release(addr)
      proc { Native.call(:atto_native_image_release, Fiddle::Pointer.new(addr)) }
    end
  end

  # What send, ask and call need to know about a compiled actor's messages.
  NativeKinds = Struct.new(:receives_kinds, :sends_kinds)

  class Runtime
    attr_reader :sys

    def initialize(substrate: "cruby", tenant_budget: 64 << 20)
      c = Native.cell
      Native.check(Native.call(:atto_system_create, ABI_MAJOR, substrate, tenant_budget, c), "system_create")
      @sys = Fiddle::Pointer.new(Native.u64(c))
      @handlers, @protocols, @previous = {}, {}, {}
      @pending = {} # actor => [handler, protocol] that waits for its MIGRATE turn
      @upgrading = Mutex.new # another thread may take the MIGRATE turn at once
      @native = nil # created with the first compiled actor
    end

    def close
      return unless @sys
      Native.call(:atto_native_host_destroy, @native) if @native
      @native = nil
      Native.call(:atto_system_destroy, @sys)
      @sys = nil
    end

    def protocol_of(id)
      @protocols[id]
    end

    def spawn(name, protocol, max_heap: 64 << 10, mailbox: 0, init: nil, &handler)
      c = Native.cell
      i = protocol.start_kind ? Native.bytes(AttoActors.encode(protocol.start_kind, init)) : nil
      Native.check(Native.call(:atto_actor_spawn, @sys, name, "ruby", protocol.ptr, i, i ? i.bytesize : 0,
                               max_heap, mailbox, c), "spawn #{name}")
      id = Native.u64(c)
      @handlers[id], @protocols[id] = handler, protocol
      id
    end

    def load_image(path, actor_type, **options)
      NativeImage.new(path, actor_type, **options)
    end

    # Run a compiled actor. It takes int messages of type message and answers with
    # ints of type reply. An image loaded with its .attoabi file knows whether it
    # replies; reply is then "Reply" unless named. Without that file, leave reply out if
    # it never sends: a call then raises ATTO_E_NO_REPLY instead of returning a made-up 0.
    def spawn_native(name, image, message: "Message", reply: nil, max_heap: 64 << 10, mailbox: 0)
      unless @native
        c = Native.cell
        Native.check(Native.call(:atto_native_host_create, @sys, c), "native_host_create")
        @native = Fiddle::Pointer.new(Native.u64(c))
      end
      # struct atto_native_options. The strings must outlive the call.
      text = [message, reply].map { |s| s && Fiddle::Pointer["#{s}\0"] }
      options = [40, mailbox, max_heap, *text.map(&:to_i), 0].pack("L2Q4")
      c = Native.cell
      Native.check(Native.call(:atto_native_spawn, @native, image.ptr, name, options, c), "spawn_native #{name}")
      id = Native.u64(c)
      @protocols[id] = NativeKinds.new({ message => "i64" }, { (reply || "Reply") => "i64" })
      id
    end

    # Give a live compiled actor new code between two of its turns. State, mailbox
    # and id stay. Raises ATTO_E_STATE if no rule can convert its state, or while an
    # earlier migration still waits. A failed migration keeps the old state and code.
    def publish(actor, image)
      raise AttoError.new(S[:ATTO_E_NO_SUCH_ACTOR], "publish: not a native actor") unless native?(actor)

      Native.check(Native.call(:atto_native_publish, @native, actor, image.ptr), "publish")
    end

    # Hot upgrade. The old handler first finishes mail that only the old protocol can read.
    # Then the block gets the MIGRATE turn (turn.migration?) and all later mail. Until then,
    # a send that only one of the two protocols can read raises AttoError.
    def upgrade(actor, protocol, &handler)
      raise AttoError.new(S[:ATTO_E_STATE], "upgrade: use publish for a native actor") if native?(actor)

      @upgrading.synchronize do
        Native.check(Native.call(:atto_actor_upgrade, @sys, actor, protocol.ptr), "upgrade")
        @pending[actor] = [handler, protocol]
      end
    end

    # Roll a waiting upgrade back if its MIGRATE turn has not started in wait_ms from now, or at
    # once for 0. The old handler keeps all mail, and controls reports rolled_back with
    # ATTO_E_TIMEOUT. Raises ATTO_E_STATE if no upgrade waits.
    def upgrade_limit(actor, wait_ms)
      Native.check(Native.call(:atto_actor_upgrade_limit, @sys, actor, wait_ms), "upgrade_limit")
    end

    def begin_migration(actor) # :nodoc:
      pending = @upgrading.synchronize { @pending.delete(actor) } or return
      @previous[actor] = [@handlers[actor], @protocols[actor]]
      @handlers[actor], @protocols[actor] = pending
    end

    def send_msg(to, type, value = nil)
      p = @protocols[to]
      send_raw(to, type, AttoActors.encode(p && p.receives_kinds[type], value))
    end

    # Request with a one-shot reply ticket; see #call for the blocking form.
    def ask(to, type, value = nil)
      p = @protocols[to]
      d = Native.bytes(AttoActors.encode(p && p.receives_kinds[type], value))
      c = Native.cell
      Native.check(Native.call(:atto_ask, @sys, to, type, d, d ? d.bytesize : 0, c), "ask #{type}")
      Ask.new(self, Native.u64(c))
    end

    # ask, then run turns on this thread until it settles. Returns [type, value];
    # raises AttoError with the outcome (ATTO_E_NO_REPLY, ATTO_E_GUEST_FAULT, ...) otherwise.
    def call(to, type, value = nil)
      a = ask(to, type, value)
      loop do
        r = a.poll
        return r if r
        raise AttoError.new(S[:ATTO_E_STATE], "call: idle before the ask settled") unless run_once
      end
    end

    def send_raw(to, type, bytes)
      d = Native.bytes(bytes)
      Native.check(Native.call(:atto_send, @sys, to, type, d, d ? d.bytesize : 0), "send #{type}")
    end

    def stop(actor)
      Native.check(Native.call(:atto_actor_stop, @sys, actor), "stop")
    end

    def state(actor)
      c = Native.cell
      Native.check(Native.call(:atto_actor_state, @sys, actor, c), "state")
      Native.i32(c)
    end

    def run_once
      c = Native.cell
      st = Native.call(:atto_next_turn, @sys, c)
      return false if st == S[:ATTO_IDLE]
      Native.check(st, "next_turn")
      t = Native.u64(c)
      if @native
        st = Native.call(:atto_native_run_turn, @native, t)
        unless st == S[:ATTO_E_NO_SUCH_ACTOR] # that one means the actor is ours
          Native.check(st, "native_run_turn")
          return true
        end
      end
      outcome, actor, migrating = 0, nil, false
      begin
        turn = Turn.new(self, t)
        actor, migrating = turn.self_id, turn.migration?
        @handlers.fetch(actor).call(turn)
      rescue StandardError
        outcome = S[:ATTO_E_GUEST_FAULT]
      end
      Native.check(Native.call(:atto_turn_end, @sys, t, outcome), "turn_end")
      if migrating
        prev = @previous.delete(actor)
        @handlers[actor], @protocols[actor] = prev if outcome != 0 && prev
      end
      true
    end

    def run
      n = 0
      n += 1 while run_once
      n
    end

    # [sender, type, payload] or nil.
    def recv
      snd, tl, pl = Native.cell, Native.cell, Native.cell
      st = Native.call(:atto_host_recv, @sys, snd, nil, 0, tl, nil, 0, pl)
      return nil if st == S[:ATTO_IDLE]
      Native.check(st, "host_recv") unless st == S[:ATTO_E_BUFFER]
      tb, pb = Native.cell(Native.u32(tl) + 1), Native.cell([Native.u32(pl), 1].max)
      Native.check(Native.call(:atto_host_recv, @sys, snd, tb, Native.u32(tl) + 1, tl, pb, Native.u32(pl), pl), "host_recv")
      [Native.u64(snd), tb[0, Native.u32(tl)], pb[0, Native.u32(pl)]]
    end

    def controls
      out = []
      a, k, d = Native.cell, Native.cell, Native.cell
      out << [Native.u64(a), Native.i32(k), Native.i32(d)] while Native.call(:atto_next_control, @sys, a, k, d).zero?
      out
    end

    def stats
      r, c, n = Native.cell, Native.cell, Native.cell
      Native.check(Native.call(:atto_system_stats, @sys, r, c, n), "stats")
      { reserved: Native.u64(r), committed: Native.u64(c), live: Native.u32(n) }
    end

    def abi_json(actor)
      n = Native.cell
      st = Native.call(:atto_actor_abi_json, @sys, actor, nil, 0, n)
      Native.check(st, "abi_json") unless st == S[:ATTO_E_BUFFER]
      b = Native.cell(Native.u32(n) + 1)
      Native.check(Native.call(:atto_actor_abi_json, @sys, actor, b, Native.u32(n) + 1, n), "abi_json")
      b[0, Native.u32(n)].force_encoding("UTF-8")
    end

    private

    def native?(actor)
      @protocols[actor].is_a?(NativeKinds)
    end
  end
end
