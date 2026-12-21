// demo.js — echo-actor demo through the console host.
"use strict";
const { spawn, send } = require("./build/Release/atto_abi.node");

const { pid, ok } = spawn(
  (actor, msg) => ({ echoed: msg, actor }),
  {
    onSpawn: (actor, init) => {
      console.log(`node actor ${actor} spawned`);
      return true;
    },
  }
);
if (!ok) {
  console.error("spawn failed");
  process.exit(1);
}
const reply = send(pid, "hello from node");
console.log(`node actor pid=${pid} echoed=${JSON.stringify(reply.echoed)}`);
if (reply.echoed !== "hello from node") process.exit(1);
