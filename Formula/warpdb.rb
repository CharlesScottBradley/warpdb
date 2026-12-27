class Warpdb < Formula
  desc "Native C++23 compiled analytical SQL engine with FTLC and C++23 fallback"
  homepage "https://github.com/CharlesScottBradley/warpdb"
  url "https://github.com/CharlesScottBradley/warpdb/archive/refs/tags/v1.5.0.tar.gz"
  # Populated with the published GitHub release tarball SHA-256 when v1.5.0 is tagged publicly
  sha256 "REPLACE_WITH_RELEASE_TARBALL_SHA256"
  # Source-available MITNC-1.0 (SPDX: LicenseRef-MITNC-1.0)
  license :cannot_represent

  depends_on "make" => :build

  def install
    # Uses ~/.ftlc/bin/ftlc or PATH ftlc if installed; otherwise compiles cleanly via system clang++/g++
    system "make", "all"
    bin.install "build/warpdb"
    lib_ext = OS.mac? ? "dylib" : "so"
    lib.install "build/libwarpdb.#{lib_ext}"
    lib.install "build/libwarpdb_adbc.#{lib_ext}"
    (include/"warpdb").install "cpp/include/warpdb/warpdb_c.h"
    (include/"warpdb").install "cpp/include/warpdb/adbc.h"
    (include/"warpdb").install "cpp/include/warpdb/version.hpp"
  end

  test do
    assert_match "warpdb 1.5.0", shell_output("#{bin}/warpdb --version")
    out = shell_output("#{bin}/warpdb --format csv -c 'SELECT 20 + 22 AS ans'")
    assert_match "42", out
    assert_predicate include/"warpdb/warpdb_c.h", :exist?
    assert_predicate include/"warpdb/adbc.h", :exist?
  end
end
