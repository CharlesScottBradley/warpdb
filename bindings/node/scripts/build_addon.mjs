#!/usr/bin/env node
import { execFileSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import { fileURLToPath } from "node:url";

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const pkgRoot = path.resolve(__dirname, "..");
const repoRoot = path.resolve(pkgRoot, "..", "..");
const outDir = path.join(pkgRoot, "build");
const outFile = path.join(outDir, "warpdb_node.node");
fs.mkdirSync(outDir, { recursive: true });

const nodePrefix = path.resolve(process.execPath, "..", "..");
const candidateIncs = [
  process.env.NODE_INCLUDE_DIR,
  path.join(nodePrefix, "include", "node"),
  "/usr/include/node",
  "/usr/local/include/node",
  "/opt/homebrew/include/node",
].filter(Boolean);

const nodeInc = candidateIncs.find((d) => fs.existsSync(path.join(d, "node_api.h")));
if (!nodeInc) {
  throw new Error(`Could not locate node_api.h (checked: ${candidateIncs.join(", ")})`);
}

const warpdbInc = path.join(repoRoot, "cpp", "include");
const warpdbLibDir = process.env.WARPDB_LIB_DIR || path.join(repoRoot, "build");
const isMac = os.platform() === "darwin";
const cxx = process.env.CXX || (isMac ? "clang++" : "g++");

const args = [
  "-std=c++23",
  "-O3",
  "-fPIC",
  "-Wall",
  "-Wextra",
  "-Werror",
  "-shared",
  `-I${nodeInc}`,
  `-I${warpdbInc}`,
  path.join(pkgRoot, "src", "addon.cc"),
  `-L${warpdbLibDir}`,
  "-lwarpdb",
  `-Wl,-rpath,${warpdbLibDir}`,
  "-o",
  outFile,
];
if (isMac) {
  args.push("-undefined", "dynamic_lookup");
}

execFileSync(cxx, args, { stdio: "inherit" });
