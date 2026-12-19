{
  "targets": [{
    "target_name": "atto_actors",
    "sources": ["src/addon.c", "../../src/actor.c"],
    "include_dirs": ["../../src/include"],
    "defines": ["NAPI_VERSION=8"],
    "cflags": ["-std=c11"]
  }]
}
