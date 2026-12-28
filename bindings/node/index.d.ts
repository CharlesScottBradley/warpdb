export type UdfPolicy = "off" | "checked" | "unrestricted";

export interface ConnectOptions {
  backend?: "warpcc-jit" | "jit" | "ftlc" | "warpcc" | "clang" | "gcc" | string;
  cacheDir?: string;
  threads?: number;
  persistentWorkers?: boolean;
  udfPolicy?: UdfPolicy | string;
  allowLocalIo?: boolean;
}

export class QueryResult {
  readonly numRows: number;
  columns(): string[];
  rows(): unknown[][];
  toObjects(): Record<string, unknown>[];
  stats(): Record<string, unknown>;
}

export class Connection {
  constructor(dbDir?: string, options?: ConnectOptions);
  defaultBackend(): string;
  setUdfPolicy(policy: UdfPolicy | string): void;
  setAllowLocalIo(allow: boolean): void;
  allowLocalIo(): boolean;
  cancel(): void;
  registerTable(name: string, dirPath: string): void;
  registerCppUdf(
    name: string,
    args: [string, string][],
    retType: string,
    body: string,
    helpers?: string
  ): void;
  sql(query: string, params?: unknown[] | Record<string, unknown>): QueryResult;
  close(): void;
}

export function connect(dbDir?: string, options?: ConnectOptions): Connection;
