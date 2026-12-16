#include "agent/skill_install.h"
#include "agent/skill_ledger.h"
#include "tests/test_util.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

namespace fs = std::filesystem;

struct TempDir {
    explicit TempDir(const std::string& name) : path("/tmp/amber_install_" + name) {
        std::error_code ec;
        fs::remove_all(path, ec);
        fs::create_directories(path, ec);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    std::string path;
};

const char* kSkillMd = "---\nname: tdd\ndescription: Test-driven development.\n---\nbody\n";

agent::SkillPayloadFile file(const std::string& path, const std::string& contents) {
    return {path, contents};
}

agent::SkillInstallRequest request(const std::string& root, const std::string& name,
                                   std::vector<agent::SkillPayloadFile> files) {
    agent::SkillInstallRequest req;
    req.name = name;
    req.dest_root = root;
    req.files = std::move(files);
    return req;
}

void write(const std::string& path, const std::string& contents) {
    fs::create_directories(fs::path(path).parent_path());
    std::ofstream f(path, std::ios::binary);
    f << contents;
}

std::string read(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

std::string make_pack_archive(const std::string& tag, bool with_symlink) {
    const std::string base = "/tmp/amber_install_pack_" + tag;
    std::error_code ec;
    fs::remove_all(base, ec);
    write(base + "/src/demo/SKILL.md", kSkillMd);
    write(base + "/src/demo/notes.md", "notes\n");
    if (with_symlink)
        fs::create_symlink("/etc/hosts", base + "/src/demo/link");
    const std::string archive = base + "/demo.tar.gz";
    const std::string cmd = "tar -czf '" + archive + "' -C '" + base + "/src' demo";
    ASSERT_EQ(std::system(cmd.c_str()), 0);
    return archive;
}

} // namespace

TEST(skill_install_writes_a_tree) {
    TempDir tmp("tree");
    const auto r = agent::install_skill_files(request(
        tmp.path, "tdd", {file("SKILL.md", kSkillMd), file("references/tests.md", "tests")}));
    ASSERT_TRUE(r.ok);
    ASSERT_EQ(r.files, 2);
    ASSERT_EQ(r.bytes, static_cast<long long>(std::string(kSkillMd).size() + 5));
    ASSERT_TRUE(fs::exists(tmp.path + "/tdd/SKILL.md"));
    ASSERT_EQ(read(tmp.path + "/tdd/references/tests.md"), std::string("tests"));
    ASSERT_TRUE(!fs::exists(tmp.path + "/.install-tdd")); // temp is gone
}

TEST(skill_install_rejects_traversal) {
    TempDir tmp("traversal");
    const auto r = agent::install_skill_files(
        request(tmp.path, "tdd", {file("SKILL.md", kSkillMd), file("../evil.md", "x")}));
    ASSERT_TRUE(!r.ok);
    ASSERT_TRUE(r.error.find("unsafe path") != std::string::npos);
    ASSERT_TRUE(!fs::exists(tmp.path + "/tdd"));
}

TEST(skill_install_rejects_missing_skill_md) {
    TempDir tmp("missing");
    const auto r = agent::install_skill_files(request(tmp.path, "tdd", {file("README.md", "x")}));
    ASSERT_TRUE(!r.ok);
    ASSERT_TRUE(r.error.find("SKILL.md") != std::string::npos);
}

TEST(skill_install_rejects_bad_frontmatter) {
    TempDir tmp("frontmatter");
    const auto r =
        agent::install_skill_files(request(tmp.path, "tdd", {file("SKILL.md", "no frontmatter")}));
    ASSERT_TRUE(!r.ok);
    ASSERT_TRUE(r.error.find("malformed") != std::string::npos);
}

TEST(skill_install_conflict_needs_replace) {
    TempDir tmp("conflict");
    ASSERT_TRUE(
        agent::install_skill_files(request(tmp.path, "tdd", {file("SKILL.md", kSkillMd)})).ok);
    const auto r =
        agent::install_skill_files(request(tmp.path, "tdd", {file("SKILL.md", kSkillMd)}));
    ASSERT_TRUE(!r.ok);
    ASSERT_TRUE(r.error.find("already installed") != std::string::npos);
}

TEST(skill_install_replace_swaps_the_tree) {
    TempDir tmp("replace");
    ASSERT_TRUE(agent::install_skill_files(
                    request(tmp.path, "tdd", {file("SKILL.md", kSkillMd), file("old.md", "o")}))
                    .ok);
    auto req = request(tmp.path, "tdd", {file("SKILL.md", kSkillMd), file("new.md", "n")});
    req.replace = true;
    ASSERT_TRUE(agent::install_skill_files(req).ok);
    ASSERT_TRUE(!fs::exists(tmp.path + "/tdd/old.md"));
    ASSERT_TRUE(fs::exists(tmp.path + "/tdd/new.md"));
}

TEST(skill_install_failure_leaves_nothing) {
    TempDir tmp("failure");
    // "a" is written as a file, then "a/b" needs "a" to be a directory: the
    // second write fails after staging started.
    const auto r = agent::install_skill_files(
        request(tmp.path, "tdd", {file("SKILL.md", kSkillMd), file("a", "x"), file("a/b", "y")}));
    ASSERT_TRUE(!r.ok);
    ASSERT_TRUE(!fs::exists(tmp.path + "/tdd"));
    for (const auto& entry : fs::directory_iterator(tmp.path)) {
        const std::string name = entry.path().filename().string();
        ASSERT_TRUE(name.rfind(".install-", 0) != 0);
    }
}

TEST(skill_install_caps_file_count) {
    TempDir tmp("cap");
    std::vector<agent::SkillPayloadFile> files{file("SKILL.md", kSkillMd)};
    for (int i = 0; i < 200; ++i)
        files.push_back(file("f" + std::to_string(i) + ".md", "x"));
    const auto r = agent::install_skill_files(request(tmp.path, "tdd", std::move(files)));
    ASSERT_TRUE(!r.ok);
    ASSERT_TRUE(r.error.find("number of files") != std::string::npos);
}

TEST(skill_install_safe_path_table) {
    ASSERT_TRUE(agent::is_safe_skill_path("SKILL.md"));
    ASSERT_TRUE(agent::is_safe_skill_path("references/tests.md"));
    ASSERT_TRUE(!agent::is_safe_skill_path(""));
    ASSERT_TRUE(!agent::is_safe_skill_path("/abs"));
    ASSERT_TRUE(!agent::is_safe_skill_path("../x"));
    ASSERT_TRUE(!agent::is_safe_skill_path("a/../b"));
    ASSERT_TRUE(!agent::is_safe_skill_path("a//b"));
    ASSERT_TRUE(!agent::is_safe_skill_path("a\\b"));
    ASSERT_TRUE(!agent::is_safe_skill_path("C:/x"));
}

TEST(skill_content_hash_is_stable_and_sensitive) {
    const std::string a = agent::skill_content_hash("hello");
    ASSERT_EQ(a, agent::skill_content_hash("hello"));
    ASSERT_TRUE(a != agent::skill_content_hash("hello!"));
    ASSERT_EQ(a.size(), static_cast<size_t>(16));
}

TEST(skill_install_adopt_reads_without_rewriting) {
    TempDir tmp("adopt");
    write(tmp.path + "/mine/SKILL.md", kSkillMd);
    write(tmp.path + "/mine/notes.md", "notes");

    const auto entry = agent::adopt_skill(tmp.path, "mine");
    ASSERT_TRUE(entry.has_value());
    ASSERT_EQ(entry->slug, std::string("mine"));
    ASSERT_EQ(entry->files, 2);
    ASSERT_EQ(entry->local_hash, agent::skill_content_hash(kSkillMd));
    ASSERT_EQ(read(tmp.path + "/mine/notes.md"), std::string("notes"));
    ASSERT_TRUE(entry->hash.empty()); // unmanaged: no remote provenance
}

TEST(skill_install_adopt_rejects_missing_skill_md) {
    TempDir tmp("adopt_missing");
    write(tmp.path + "/mine/notes.md", "notes");
    ASSERT_TRUE(!agent::adopt_skill(tmp.path, "mine").has_value());
    ASSERT_TRUE(!agent::adopt_skill(tmp.path, "nope").has_value());
}

TEST(skill_ledger_round_trip) {
    TempDir tmp("ledger");
    const std::string path = tmp.path + "/.lock.json";
    agent::LedgerEntry e;
    e.id = "acme/skills/tdd";
    e.source = "acme/skills";
    e.slug = "tdd";
    e.ref = "main";
    e.hash = "abc";
    e.local_hash = "def";
    e.category = "engineering";
    e.installed_at_ms = 123;
    e.files = 2;
    e.bytes = 42;
    e.enabled = true;

    {
        agent::SkillLedger ledger(path);
        ledger.load();
        ASSERT_TRUE(ledger.upsert("tdd", e));
    }
    agent::SkillLedger reloaded(path);
    reloaded.load();
    const auto found = reloaded.find("tdd");
    ASSERT_TRUE(found.has_value());
    ASSERT_EQ(found->id, std::string("acme/skills/tdd"));
    ASSERT_EQ(found->hash, std::string("abc"));
    ASSERT_EQ(found->local_hash, std::string("def"));
    ASSERT_EQ(found->files, 2);
    ASSERT_EQ(found->bytes, 42);

    ASSERT_TRUE(reloaded.remove("tdd"));
    ASSERT_TRUE(!reloaded.find("tdd").has_value());
}

TEST(skill_ledger_tolerates_corrupt_file) {
    TempDir tmp("ledger_corrupt");
    const std::string path = tmp.path + "/.lock.json";
    {
        std::ofstream f(path);
        f << "not json";
    }
    agent::SkillLedger ledger(path);
    ledger.load();
    ASSERT_EQ(static_cast<int>(ledger.entries().size()), 0);
}

TEST(skill_install_rejects_duplicate_paths) {
    TempDir tmp("duplicate");
    const auto r = agent::install_skill_files(
        request(tmp.path, "tdd", {file("SKILL.md", kSkillMd), file("SKILL.md", kSkillMd)}));
    ASSERT_TRUE(!r.ok);
    ASSERT_TRUE(r.error.find("duplicate") != std::string::npos);
}

TEST(skill_install_rejects_the_size_cap) {
    TempDir tmp("size");
    const std::string huge(10 * 1024 * 1024 + 1, 'x');
    const auto r = agent::install_skill_files(
        request(tmp.path, "tdd", {file("SKILL.md", kSkillMd), file("big.bin", huge)}));
    ASSERT_TRUE(!r.ok);
    ASSERT_TRUE(r.error.find("size cap") != std::string::npos);
}

TEST(skill_install_rejects_an_empty_file_set) {
    TempDir tmp("empty");
    const auto r = agent::install_skill_files(request(tmp.path, "tdd", {}));
    ASSERT_TRUE(!r.ok);
    ASSERT_TRUE(r.error.find("number of files") != std::string::npos);
}

TEST(skill_install_adopt_rejects_a_symlink) {
    TempDir tmp("adopt_symlink");
    write(tmp.path + "/mine/SKILL.md", kSkillMd);
    write(tmp.path + "/outside.md", "outside");
    std::error_code ec;
    fs::create_symlink(tmp.path + "/outside.md", tmp.path + "/mine/link.md", ec);
    if (!ec)
        ASSERT_TRUE(!agent::adopt_skill(tmp.path, "mine").has_value());
}

TEST(skill_install_adopt_rejects_bad_frontmatter) {
    TempDir tmp("adopt_bad");
    write(tmp.path + "/mine/SKILL.md", "no frontmatter");
    ASSERT_TRUE(!agent::adopt_skill(tmp.path, "mine").has_value());
}

TEST(skill_install_pack_rejects_a_symlink_archive_entry) {
    const std::string archive = make_pack_archive("symlink", true);
    const std::string dest = "/tmp/amber_install_pack_symlink/skills";
    const std::string err = agent::install_skill_pack(archive, dest);
    ASSERT_TRUE(!err.empty());
    ASSERT_TRUE(err.find("unsafe") != std::string::npos);
    ASSERT_TRUE(!fs::exists(dest + "/demo"));
    fs::remove_all("/tmp/amber_install_pack_symlink");
}

TEST(skill_install_pack_does_not_follow_a_predictable_temp_symlink) {
    const std::string archive = make_pack_archive("temp", false);
    const std::string base = "/tmp/amber_install_pack_temp";
    const std::string victim = base + "/victim.txt";
    write(victim, "original\n");
    const std::string predictable =
        "/tmp/amber-skill-install-" + std::to_string(getpid()) + ".tar.gz";
    std::error_code ec;
    fs::remove(predictable, ec);
    fs::create_symlink(victim, predictable, ec);
    ASSERT_FALSE(static_cast<bool>(ec));

    const std::string dest = base + "/skills";
    const std::string err = agent::install_skill_pack(archive, dest);
    const std::string content = read(victim);
    fs::remove(predictable, ec);
    ASSERT_TRUE(err.empty());
    ASSERT_EQ(content, std::string("original\n"));
    ASSERT_TRUE(fs::exists(dest + "/demo/SKILL.md"));
    fs::remove_all(base);
}

TEST(skill_install_records_the_audit_verdict_it_was_given) {
    TempDir env("audit");
    agent::SkillDetail detail;
    detail.ref.id = "acme/skills/tdd";
    detail.ref.name = "tdd";
    detail.ref.source = "acme/skills";
    detail.hash = "sha-1";
    detail.default_branch = "main";
    detail.audit = agent::AuditVerdict::Warn;
    std::vector<agent::SkillPayloadFile> files{
        {"SKILL.md", "---\nname: tdd\ndescription: d\n---\nbody\n"}};
    agent::SkillInstallRequest request;
    request.name = "tdd";
    request.dest_root = env.path + "/skills";
    request.files = files;
    request.replace = false;
    const agent::SkillInstallResult result = agent::install_skill_files(request);
    ASSERT_TRUE(result.ok);

    const agent::LedgerEntry entry = agent::ledger_entry_for(detail, "tdd", files, result, true);
    ASSERT_EQ(entry.audit, std::string("warn"));

    agent::SkillLedger ledger = agent::SkillLedger::for_root(request.dest_root);
    ledger.upsert("tdd", entry);
    agent::SkillLedger reloaded = agent::SkillLedger::for_root(request.dest_root);
    reloaded.load();
    ASSERT_TRUE(reloaded.find("tdd").has_value());
    ASSERT_EQ(reloaded.find("tdd")->audit, std::string("warn"));
}
