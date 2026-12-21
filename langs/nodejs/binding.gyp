{
  "targets": [
    {
      "target_name": "atto_abi",
      "sources": ["src/atto_abi.cc"],
      "include_dirs": ["../../src/include"],
      "libraries": [
        "<!(node -p \"require('path').resolve(__dirname, '../../build/libatto_abi.a')\")"
      ],
      "cflags_cc": ["-std=c++17"]
    }
  ]
}
