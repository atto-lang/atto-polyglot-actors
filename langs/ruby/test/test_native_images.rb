# frozen_string_literal: true

# Compiled Atto actors next to Ruby actors, using the images `make images` builds.
require "json"
require "minitest/autorun"
require_relative "../lib/atto_actors"

class NativeImagesTest < Minitest::Test
  A = AttoActors
  ROOT = File.expand_path("../../..", __dir__)
  IMAGES = File.join(ROOT, "build/images")
  system("make", "-s", "-C", ROOT, "images", exception: true)

  def setup
    @rt = A::Runtime.new
  end

  def teardown
    @rt.close
  end

  def load(name, **options)
    @rt.load_image(File.join(IMAGES, "#{name}.image"), "Counter", **options)
  end

  def counter(**options)
    @rt.spawn_native("counter", load("v1"), message: "Add", reply: "Total", **options)
  end

  def add(id, value)
    @rt.call(id, "Add", value).last
  end

  def assert_status(status, &block)
    assert_equal A::S.fetch(status), assert_raises(A::AttoError, &block).status
  end

  def test_calls_isolation_code_swap_and_migration
    a, b = counter, counter
    assert_equal ["Total", 5], @rt.call(a, "Add", 5)
    assert_equal 100, add(b, 100)
    @rt.publish(a, load("doubles"))
    assert_equal 15, add(a, 5)
    assert_status(:ATTO_E_STATE) { @rt.publish(a, load("renames")) }
    @rt.publish(a, load("adds_field", manifest: File.join(IMAGES, "adds_field.manifest")))
    assert_equal 16_006, add(a, 1)
    assert_equal %w[total seen], JSON.parse(@rt.abi_json(a))["state_schema"]["fields"].map { |f| f["name"] }
    assert_includes @rt.controls.map { |c| c[1] }, A::CONTROL[:upgraded]
  end

  def test_an_attoabi_file_says_whether_the_actor_replies
    abi = ->(name) { { manifest: File.join(IMAGES, "#{name}.attoabi") } }
    a = @rt.spawn_native("a", load("adds_field", **abi["adds_field"]))
    assert_equal ["Reply", 1006], @rt.call(a, "Message", 1)
    silent = load("v1", **abi["silent"])
    b = @rt.spawn_native("b", silent)
    assert_status(:ATTO_E_NO_REPLY) { @rt.call(b, "Message", 1) }
    assert_status(:ATTO_E_INVALID_ARG) { @rt.spawn_native("c", silent, reply: "Total") }
    assert_status(:ATTO_E_ABI_MISMATCH) { load("v1", **abi["adds_field"]) }
  end

  def test_a_ruby_actor_talks_to_a_compiled_one
    native, seen = counter, []
    p = A::Protocol.new(receives: { "Go" => "i64", "Total" => "i64" }, sends: { "Add" => "i64" })
    relay = @rt.spawn("relay", p) { |t| t.type == "Go" ? t.send_to(native, "Add", t.value) : seen << t.value }
    @rt.send_msg(relay, "Go", 20)
    @rt.send_msg(relay, "Go", 22)
    @rt.run
    assert_equal [20, 42], seen
    assert_status(:ATTO_E_NO_SUCH_ACTOR) { @rt.publish(relay, load("v1")) }
    assert_status(:ATTO_E_STATE) { @rt.upgrade(native, A::Protocol.new(state_version: 2)) { |_| nil } }
  end

  def test_failures_stay_contained
    a, b, quiet = counter, counter, counter(reply: nil)
    assert_status(:ATTO_E_GUEST_FAULT) { add(a, -5) }
    assert_equal A::FAILED, @rt.state(a)
    assert_status(:ATTO_E_NO_REPLY) { @rt.call(quiet, "Add", 1) }
    assert_equal 13, add(b, 13) # the fixture refuses to convert 13
    @rt.publish(b, load("converts"))
    assert_equal 14, add(b, 1)
    assert_includes @rt.controls.map { |c| c[1] }, A::CONTROL[:rolled_back]
  end

  def test_refused_images
    digest = File.read(File.join(IMAGES, "v1.sha256")).strip
    load("v1", sha256: digest)
    assert_status(:ATTO_E_INVALID_ARG) { load("doubles", sha256: digest) }
    assert_status(:ATTO_E_ABI_MISMATCH) { load("unstubbed") }
    assert_status(:ATTO_E_ABI_MISMATCH) { load("v1", manifest: File.join(IMAGES, "adds_field.manifest")) }
    assert_raises(Errno::ENOENT) { load("missing") }
    assert_raises(ArgumentError) { load("v1", sha256: "abcd") }
  end
end
