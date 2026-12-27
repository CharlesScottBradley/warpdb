"use strict";

const path = require("node:path");
const addon = require(path.join(__dirname, "build", "warpdb_node.node"));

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
        obj[cols[i]] = r[i];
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
    const backend = options.backend || "";
    const cacheDir = options.cacheDir || "";
    const threads = options.threads || 0;
    const persistent = options.persistentWorkers === false ? 0 : 1;
    this._handle = addon.open(dbDir || "", backend, cacheDir, threads, persistent);
  }

  defaultBackend() {
    return addon.defaultBackend(this._handle);
  }

  registerTable(name, dirPath) {
    addon.registerTable(this._handle, name, dirPath);
  }

  registerCppUdf(name, args, retType, body, helpers = "") {
    addon.registerUdf(this._handle, name, JSON.stringify(args), retType, body, helpers);
  }

  sql(query, params = null) {
    const opts = {};
    if (params) {
      if (Array.isArray(params)) {
        const pm = {};
        for (let i = 0; i < params.length; i++) pm[String(i + 1)] = params[i];
        opts.params = pm;
      } else {
        opts.params = params;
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
