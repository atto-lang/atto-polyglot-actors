{
  "variables": { "with_console_abi%": 0 },
  "targets": [{
    "target_name": "atto_actors",
    "sources": ["src/addon.c", "../../src/actor.c"],
    "include_dirs": ["../../src/include"],
    "defines": ["NAPI_VERSION=8"],
    "cflags": ["-std=c11"],
    "conditions": [
      ["OS!='win'", { "sources": ["../../src/native_image.c"] }],
      ["OS=='linux'", { "libraries": ["-ldl"] }]
    ]
  }],
  "conditions": [
    ["with_console_abi==1", {
      "targets": [{
        "target_name": "atto_abi",
        "sources": ["src/atto_abi.cc"],
        "include_dirs": ["../../src/include", "<!(node -p \"require('node-addon-api').include_dir\")"],
        "libraries": ["<(module_root_dir)/../../build/libatto_abi.a"],
        "defines": ["NAPI_DISABLE_CPP_EXCEPTIONS"],
        "cflags_cc": ["-std=c++17"]
      }]
    }]
  ]
}
