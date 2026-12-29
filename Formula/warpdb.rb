class Warpdb < Formula
  desc "Native C++23 compiled analytical SQL engine with FTLC and C++23 fallback"
  homepage "https://github.com/CharlesScottBradley/warpdb"
  # Release checklist before publishing to a Homebrew tap:
  #   1. Tag and push the GitHub release (e.g. v2.1.1).
  #   2. Compute the release tarball digest:
  #        curl -fsSL https://github.com/CharlesScottBradley/warpdb/archive/refs/tags/v2.1.1.tar.gz | shasum -a 256
  #   3. Uncomment `url` and set `sha256` to that exact 64-character hex digest.
  # url "https://github.com/CharlesScottBradley/warpdb/archive/refs/tags/v2.1.1.tar.gz"
  # sha256 "<POPULATE_FROM_RELEASE_TARBALL_SHASUM_256>"
  head "https://github.com/CharlesScottBradley/warpdb.git", branch: "main"
  # Source-available MITNC-1.0 (SPDX: LicenseRef-MITNC-1.0)
  license :cannot_represent

  depends_on "make" => :build

  def install
    # Build deterministically via Homebrew's superenv C++23 compiler with -pthread/$(DL_LIB);
    # libwarpdb_adbc links dynamically against libwarpdb using @loader_path / $ORIGIN rpath.
    system "make", "-j#{ENV.make_jobs}", "all", "FTLC=", "CXX_SHARED=#{ENV.cxx}"
    bin.install "build/warpdb"
    lib_ext = OS.mac? ? "dylib" : "so"
    lib.install "build/libwarpdb.#{lib_ext}"
    lib.install "build/libwarpdb_adbc.#{lib_ext}"
    if OS.mac?
      system "install_name_tool", "-id", "#{opt_lib}/libwarpdb.dylib", "#{lib}/libwarpdb.dylib"
      system "install_name_tool", "-id", "#{opt_lib}/libwarpdb_adbc.dylib", "#{lib}/libwarpdb_adbc.dylib"
      system "install_name_tool", "-change", "@rpath/libwarpdb.dylib", "#{opt_lib}/libwarpdb.dylib",
             "#{lib}/libwarpdb_adbc.dylib"
    end
    (include/"warpdb").install "cpp/include/warpdb/warpdb_c.h"
    (include/"warpdb").install "cpp/include/warpdb/adbc.h"
    (include/"warpdb").install "cpp/include/warpdb/version.hpp"
  end

  test do
    assert_match "warpdb", shell_output("#{bin}/warpdb --version")
    out = shell_output("#{bin}/warpdb --format csv -c 'SELECT 20 + 22 AS ans'")
    assert_match "42", out
    assert_predicate include/"warpdb/warpdb_c.h", :exist?
    assert_predicate include/"warpdb/adbc.h", :exist?
    lib_ext = OS.mac? ? "dylib" : "so"
    assert_predicate lib/"libwarpdb.#{lib_ext}", :exist?
    assert_predicate lib/"libwarpdb_adbc.#{lib_ext}", :exist?
  end
end
