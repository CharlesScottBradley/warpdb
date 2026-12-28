"use strict";

const path = require("node:path");
const addon = require(path.join(__dirname, "build", "warpdb_node.node"));

function normalizeParamValue(v) {
  if (v === null || v === undefined) return null;
  if (typeof v === "bigint") {
    return { __warp_type__: "int64", v: v.toString() };
  }
  if (typeof v === "number") {
    if (Number.isNaN(v)) return { __warp_type__: "float64", v: "nan" };
    if (!Number.isFinite(v)) return { __warp_type__: "float64", v: v > 0 ? "inf" : "-inf" };
    return v;
  }
  if (v instanceof Date) {
    return { __warp_type__: "timestamptz", v: v.toISOString() };
  }
  if (Buffer.isBuffer(v) || v instanceof Uint8Array) {
    return { __warp_type__: "bytes", hex: Buffer.from(v).toString("hex") };
  }
  return v;
}

class QueryResult {
  constructor(raw) {
    this.numRows = raw.numRows;
    this._columns = raw.columns;
    this._rows = raw.rows;
    this._statsJson = raw.statsJson;
  }

  columns() {
    return this._columns.slice();
  }

  rows() {
    return this._rows;
  }

  toObjects() {
    const cols = this._columns;
    return this._rows.map((r) => {
      const obj = {};
      for (let i = 0; i < cols.length; i++) {
        Object.defineProperty(obj, cols[i], {
          value: r[i],
          writable: true,
          enumerable: true,
          configurable: true,
        });
      }
      return obj;
    });
  }

  stats() {
    return JSON.parse(this._statsJson || "{}");
  }
}

class Connection {
  constructor(dbDir = "", options = {}) {
    if (typeof dbDir !== "string") {
      throw new TypeError("dbDir must be a string");
    }
    const opts = options || {};
    const backend = opts.backend || "";
    const cacheDir = opts.cacheDir || "";
    const threads = opts.threads || 0;
    const persistent = opts.persistentWorkers === false ? 0 : 1;
    const handle = addon.open(dbDir, backend, cacheDir, threads, persistent);
    try {
      if (opts.udfPolicy !== undefined && opts.udfPolicy !== null) {
        addon.setUdfPolicy(handle, String(opts.udfPolicy));
      }
      if (opts.allowLocalIo !== undefined && opts.allowLocalIo !== null) {
        addon.setAllowLocalIo(handle, Boolean(opts.allowLocalIo));
      }
    } catch (err) {
      addon.close(handle);
      throw err;
    }
    this._handle = handle;
  }

  defaultBackend() {
    return addon.defaultBackend(this._handle);
  }

  setUdfPolicy(policy) {
    addon.setUdfPolicy(this._handle, policy);
  }

  setAllowLocalIo(allow) {
    addon.setAllowLocalIo(this._handle, Boolean(allow));
  }

  allowLocalIo() {
    return addon.getAllowLocalIo(this._handle);
  }

  cancel() {
    if (this._handle) {
      addon.cancel(this._handle);
    }
  }

  registerTable(name, dirPath) {
    addon.registerTable(this._handle, name, dirPath);
  }

  registerCppUdf(name, args, retType, body, helpers = "") {
    addon.registerUdf(this._handle, name, JSON.stringify(args), retType, body, helpers);
  }

  sql(query, params = null) {
    if (typeof query !== "string") {
      throw new TypeError("SQL query must be a string");
    }
    const opts = {};
    if (params !== null && params !== undefined) {
      if (Array.isArray(params)) {
        const pm = {};
        for (let i = 0; i < params.length; i++) pm[String(i + 1)] = normalizeParamValue(params[i]);
        opts.params = pm;
      } else {
        const pm = {};
        for (const [k, v] of Object.entries(params)) pm[k] = normalizeParamValue(v);
        opts.params = pm;
      }
    }
    const raw = addon.execute(this._handle, query, JSON.stringify(opts));
    return new QueryResult(raw);
  }

  close() {
    if (this._handle) {
      addon.close(this._handle);
      this._handle = null;
    }
  }
}

function connect(dbDir = "", options = {}) {
  return new Connection(dbDir, options);
}

module.exports = { connect, Connection, QueryResult };
