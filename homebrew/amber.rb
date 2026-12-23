# Homebrew formula for amber (Apple Silicon only — Intel macOS builds were
# retired; the release workflow ships darwin-arm64 tarballs only).
#
# The release tarball (amber-<ver>-darwin-arm64.tar.gz) is a staged install
# tree: bin/, lib/, include/, share/amber/. This formula installs that tree
# into the Cellar prefix. The installed app resolves its data files relative
# to argv0 (<prefix>/bin/amber -> <prefix>/share/amber), so the layout works
# from any Homebrew prefix.

class Amber < Formula
  desc "C++ AI agent harness with a headless CLI and ncurses TUI"
  homepage "https://github.com/jtrefon/amber"
  license "Apache-2.0"

  # Bump per release; the release workflow names the tarball amber-<ver>-darwin-arm64.
  version "0.9.0"

  url "https://github.com/jtrefon/amber/releases/download/v#{version}/amber-#{version}-darwin-arm64.tar.gz"
  sha256 "7d0b02d8b92180643618a72806dd9c068d1226a2006a7939934989eb62e92ca2"

  depends_on "ncurses"

  def install
    # Homebrew normally removes the single usr directory during extraction.
    root = Pathname("usr/local").directory? ? Pathname("usr/local") : Pathname("local")
    bin.install (root/"bin").children
    lib.install (root/"lib").children
    include.install root/"include/amber-agent"
    libexec.install root/"libexec/amber"
    share.install root/"share/amber", root/"share/amber-bench"
    (share/"doc/amber-agent").install (root/"share/doc/amber-agent").children
    man1.install (root/"share/man/man1").children
    Dir[lib/"pkgconfig/*.pc"].each do |pc|
      inreplace pc, "/usr/local", prefix.to_s
    end
  end

  test do
    assert_match version.to_s, shell_output("#{bin}/amber-cli --version")
    assert_path_exists include/"amber-agent/agent/agent.h"
    assert_path_exists share/"doc/amber-agent/THIRD_PARTY_LICENSES"
  end
end
