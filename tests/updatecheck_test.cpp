// Update checks (src/updatecheck.h): versions, GitHub release JSON, the right download, install kinds.
#include "updatecheck.h"

#include <cstdio>

using namespace mf::updatecheck;

static int failures = 0;
static void check(bool ok, const char *what) {
    std::printf("[%s] %s\n", ok ? " OK " : "FAIL", what);
    if (!ok) ++failures;
}

int main() {
    check(Version::parse("v0.3.2") == Version{0, 3, 2}, "version: v0.3.2");
    check(Version::parse("1.10") == Version{1, 10, 0}, "version: 1.10 -> 1.10.0");
    check(!Version::parse("0.4.0-rc1").valid(), "version: pre-releases aren't offered");
    check(!Version::parse("latest").valid(), "version: junk rejected");
    check(Version::parse("0.3.2") < Version::parse("0.3.10"), "version: 0.3.2 < 0.3.10 (numbers, not text)");
    check(Version::parse("0.9.9") < Version::parse("1.0.0"), "version: 0.9.9 < 1.0.0");
    check(!(Version::parse("0.3.2") < Version::parse("0.3.2")), "version: equal isn't newer");

    const QByteArray json = R"({"tag_name":"v0.4.0","html_url":"https://github.com/StuartW-Source/micforge/releases/tag/v0.4.0",
        "body":"**Fixed** things","draft":false,"prerelease":false,"assets":[
        {"name":"MicForge-0.4.0-windows-x64.zip","size":57625630,"digest":"sha256:ABCDEF0123",
         "browser_download_url":"https://github.com/StuartW-Source/micforge/releases/download/v0.4.0/MicForge-0.4.0-windows-x64.zip"},
        {"name":"MicForge-0.3.2-windows-x64.zip","size":1,"browser_download_url":"https://example.com/old.zip"}]})";
    Release r = parseRelease(json, "windows-x64.zip");
    check(r.valid && r.version == Version{0, 4, 0}, "release: version from the tag");
    check(r.assetName == "MicForge-0.4.0-windows-x64.zip" && r.assetSize == 57625630, "release: picks this version's Windows zip");
    check(r.sha256 == "abcdef0123", "release: GitHub's SHA-256, lower case");
    check(r.notes.contains("Fixed") && r.pageUrl.startsWith("https://"), "release: notes and page");
    Release lin = parseRelease(json, "");
    check(lin.valid && lin.assetUrl.isEmpty(), "release: Linux gets no download (the package manager updates)");

    const QByteArray http = R"({"tag_name":"v0.4.0","assets":[{"name":"MicForge-0.4.0-windows-x64.zip","browser_download_url":"http://evil/x.zip"}]})";
    check(parseRelease(http, "windows-x64.zip").assetUrl.isEmpty(), "release: plain-http downloads are refused");
    check(!parseRelease(http, "windows-x64.zip", true).assetUrl.isEmpty(), "release: http only with the test switch");
    check(!parseRelease(R"({"tag_name":"v0.5.0","prerelease":true})", "").valid, "release: pre-release ignored");
    check(!parseRelease(R"({"tag_name":"v0.5.0","draft":true})", "").valid, "release: draft ignored");
    check(!parseRelease("not json", "").valid, "release: broken answer ignored");

    check(installKind("C:/Users/x/MicForge", true, true, "") == InstallKind::WindowsPortable, "install: Windows folder you can write");
    check(installKind("C:/Program Files/MicForge", true, false, "") == InstallKind::WindowsReadOnly, "install: read-only Windows folder");
    check(installKind("/usr/bin", false, false, "/home/a") == InstallKind::LinuxPackage, "install: /usr = package manager");
    check(installKind("/home/a/.local/bin", false, true, "/home/a") == InstallKind::LinuxLocal, "install: ~/.local = install.sh");
    check(installKind("/home/a/src/micforge/build", false, true, "/home/a") == InstallKind::Development, "install: build folder");

    std::printf("\nupdate check tests: %s (%d failure%s)\n", failures ? "FAILED" : "ALL PASSED", failures, failures == 1 ? "" : "s");
    return failures ? 1 : 0;
}
