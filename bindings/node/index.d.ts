export interface ConnectOptions {
  backend?: "ftlc" | "warpcc" | "clang" | "gcc" | string;
  cacheDir?: string;
  threads?: number;
  persistentWorkers?: boolean;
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
