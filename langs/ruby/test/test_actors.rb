# frozen_string_literal: true

# Conformance scenario for the Ruby binding (mirrors src/tests/test_core.c).
require "minitest/autorun"
require_relative "../lib/atto_actors"

class AttoActorsTest < Minitest::Test
  A = AttoActors
  COUNTER = { receives: { "Inc" => "i64", "Get" => "unit", "Boom" => "unit" },
              sends: { "Value" => "i64" }, fields: { "count" => ["i64", 0] } }.freeze

  def counter
    lambda do |t|
      case t.type
      when "Inc" then t.set_i64("count", t.get_i64("count") + t.value)
      when "Get" then t.reply("Value", t.get_i64("count"))
      when "Boom"
        t.reply("Value", -1)
        raise "guest bug"
      end
    end
  end

  def setup
    @rt = A::Runtime.new
  end

  def teardown
    @rt.close
  end

  def assert_status(status)
    err = assert_raises(A::AttoError) { yield }
    assert_equal A::S.fetch(status), err.status
  end

  def test_roundtrip_and_isolation
    a = @rt.spawn("a", A::Protocol.new(**COUNTER), &counter)
    b = @rt.spawn("b", A::Protocol.new(**COUNTER), &counter)
    @rt.send_msg(a, "Inc", 40)
    @rt.send_msg(a, "Inc", 2)
    @rt.send_msg(b, "Inc", 1000)
    @rt.send_msg(a, "Get")
    @rt.send_msg(b, "Get")
    assert_equal 5, @rt.run
    got = {}
    while (m = @rt.recv)
      got[m[0]] = A.decode("i64", m[2])
    end
    assert_equal({ a => 42, b => 1000 }, got)
  end

  def test_neutral_type_contract
    a = @rt.spawn("a", A::Protocol.new(**COUNTER), &counter)
    assert_status(:ATTO_E_PROTOCOL) { @rt.send_raw(a, "Nope", "") }
    assert_status(:ATTO_E_PAYLOAD) { @rt.send_raw(a, "Inc", "\x01\x02") }
    f = @rt.spawn("f", A::Protocol.new(receives: { "Flag" => "bool" })) { |_t| nil }
    assert_status(:ATTO_E_PAYLOAD) { @rt.send_raw(f, "Flag", "\x02") }
  end

  def test_guest_fault_isolated
    a = @rt.spawn("a", A::Protocol.new(**COUNTER), &counter)
    before = @rt.stats[:reserved]
    @rt.send_msg(a, "Boom")
    @rt.run
    assert_equal A::FAILED, @rt.state(a)
    assert_nil @rt.recv
    assert_equal before - (64 << 10), @rt.stats[:reserved]
    assert_equal [[a, A::CONTROL[:failed], A::S[:ATTO_E_GUEST_FAULT]]], @rt.controls
  end

  def test_admission
    rt = A::Runtime.new(tenant_budget: 100_000)
    rt.spawn("a", A::Protocol.new(**COUNTER), max_heap: 80_000, &counter)
    assert_status(:ATTO_E_ADMISSION) { rt.spawn("b", A::Protocol.new(**COUNTER), max_heap: 80_000, &counter) }
    rt.close
  end

  def test_wake_ticket_from_thread
    ticket = nil
    proto = A::Protocol.new(receives: { "Start" => "unit", "Done" => "i64" }, sends: { "Value" => "i64" })
    a = @rt.spawn("w", proto) do |t|
      if t.type == "Start" then ticket = t.ticket
      else t.send_to(A::HOST, "Value", t.value * 2)
      end
    end
    @rt.send_msg(a, "Start")
    @rt.run
    Thread.new { ticket.wake("Done", 21) }.join
    assert_status(:ATTO_E_TICKET) { ticket.wake("Done", 1) }
    @rt.run
    assert_equal 42, A.decode("i64", @rt.recv[2])
  end

  def test_hot_upgrade_with_rollback
    a = @rt.spawn("a", A::Protocol.new(**COUNTER), &counter)
    @rt.send_msg(a, "Inc", 5)
    @rt.run
    v2 = -> { A::Protocol.new(receives: { "Get" => "unit" }, sends: { "Value" => "f64" }, state_version: 2,
                              fields: { "count" => ["i64", 0], "avg" => ["f64", 8] }) }
    @rt.upgrade(a, v2.call) do |t|
      t.set_i64("count", 999)
      raise "migration bug"
    end
    @rt.run
    @rt.send_msg(a, "Get")
    @rt.run
    assert_equal 5, A.decode("i64", @rt.recv[2])
    @rt.upgrade(a, v2.call) do |t|
      if t.migration? then t.set_f64("avg", t.get_i64("count") / 2.0)
      else t.reply("Value", t.get_f64("avg"))
      end
    end
    @rt.run
    @rt.send_msg(a, "Get")
    @rt.run
    assert_equal 2.5, A.decode("f64", @rt.recv[2])
    assert_equal [A::CONTROL[:rolled_back], A::CONTROL[:upgraded]], @rt.controls.map { |c| c[1] }
  end

  def test_abi_descriptor
    a = @rt.spawn("counter", A::Protocol.new(**COUNTER), &counter)
    j = @rt.abi_json(a)
    assert_includes j, '"substrate":"cruby"'
    assert_includes j, '"guest_language":"ruby"'
  end
end
