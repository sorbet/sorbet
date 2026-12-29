#include "doctest/doctest.h"
// has to go first as it violates our requirements
#include "ast/Helpers.h"
#include "core/ErrorQueue.h"
#include "core/FileHash.h"
#include "core/serialize/pickler.h"
#include "core/serialize/serialize.h"
#include "spdlog/sinks/stdout_color_sinks.h"
#include "spdlog/spdlog.h"

using namespace std;

namespace sorbet::core::serialize {

auto logger = spdlog::stderr_color_mt("serialize_test");

TEST_CASE("U4") {
    Pickler p;
    p.putU4(0);
    p.putU4(1);
    p.putU4(4294967295);
    auto u = UnPickler::create(p.result(), *logger);
    CHECK_EQ(u.getU4(), 0);
    CHECK_EQ(u.getU4(), 1);
    CHECK_EQ(u.getU4(), 4294967295);
}

TEST_CASE("U4U1") {
    Pickler p;
    p.putU4(0);
    p.putU4(0);
    p.putStr("aaaaa");
    p.putU4(0);
    p.putU4(0);
    p.putU1(1);
    p.putU4(1);
    p.putU1(0);
    p.putU4(4294967295);
    auto u = UnPickler::create(p.result(), *logger);
    // Check the wire format independently of getU4: each zero takes exactly one byte.
    CHECK_EQ(u.getU1(), 0);
    CHECK_EQ(u.getU1(), 0);
    CHECK_EQ(u.getStr(), "aaaaa");
    CHECK_EQ(u.getU4(), 0);
    CHECK_EQ(u.getU4(), 0);
    CHECK_EQ(u.getU1(), 1);
    CHECK_EQ(u.getU4(), 1);
    CHECK_EQ(u.getU1(), 0);
    CHECK_EQ(u.getU4(), 4294967295);
}

TEST_CASE("U8") {
    Pickler p;
    p.putS8(0);
    p.putS8(1);
    p.putS8(-1);
    p.putS8(9223372036854775807);
    auto u = UnPickler::create(p.result(), *logger);
    CHECK_EQ(u.getS8(), 0);
    CHECK_EQ(u.getS8(), 1);
    CHECK_EQ(u.getS8(), -1);
    CHECK_EQ(u.getS8(), 9223372036854775807);
}

TEST_CASE("Strings") {
    Pickler p;
    p.putStr("");
    p.putStr("a");
    p.putStr("aaaaa");
    p.putStr("1");
    p.putStr("Z");
    p.putStr("НЯ");
    auto binaryString = "\0\0\0\t\n\f\rНЯЯЯЯЯ"sv;
    p.putStr(binaryString);
    auto u = UnPickler::create(p.result(), *logger);
    CHECK_EQ(u.getStr(), "");
    CHECK_EQ(u.getStr(), "a");
    CHECK_EQ(u.getStr(), "aaaaa");
    CHECK_EQ(u.getStr(), "1");
    CHECK_EQ(u.getStr(), "Z");
    CHECK_EQ(u.getStr(), "НЯ");
    CHECK_EQ(u.getStr(), binaryString);
}

TEST_CASE("LocOffset zigzag encoding for trees") {
    GlobalState gs(make_shared<ErrorQueue>(*logger, *logger));
    File file{"locs.rb", string(32, ' '), File::Type::Normal};
    const LocOffsets rootLoc{4, 30};
    const LocOffsets locs[] = {{4, 8}, {23, 29}, {7, 11}, LocOffsets::none(), {0, 0}, {2, 5}};
    ast::Array::ENTRY_store elems;
    for (auto loc : locs) {
        elems.emplace_back(ast::make_expression<ast::Self>(loc));
    }
    ast::ParsedFile tree{ast::make_expression<ast::Array>(rootLoc, move(elems)), FileRef{}};

    auto decoded = Serializer::loadTree(gs, file, Serializer::storeTree(file, tree, {}), {});
    auto &array = ast::cast_tree_nonnull<ast::Array>(decoded);
    CHECK(array.loc == rootLoc);
    REQUIRE_EQ(array.elems.size(), std::size(locs));
    for (size_t i = 0; i < std::size(locs); ++i) {
        CHECK(array.elems[i].loc() == locs[i]);
    }
}

TEST_CASE("Cached trees restore the exact file-local symbol hashes") {
    auto gs = GlobalState::makeEmptyGlobalStateForHashing(*logger);
    auto baseline = gs->hash(0)->retypecheckableSymbolHashes;
    REQUIRE_GT(baseline.size(), 2);
    auto expected = baseline;
    WithoutUniqueNameHash newName;
    newName._hashValue = 1;
    REQUIRE_LT(newName, expected.front().nameHash);
    bool expectSmallRecord = false;

    SUBCASE("all built-ins are unchanged") {
        expectSmallRecord = true;
    }
    SUBCASE("one new name and two changed built-ins") {
        expected.front().symbolHash ^= 1;
        expected.back().symbolHash ^= 1;
        expected.insert(expected.begin(), {newName, 123});
        expectSmallRecord = true;
    }
    SUBCASE("a missing built-in, even with the same number of names") {
        expected.erase(expected.begin() + 1);
        expected.insert(expected.begin(), {newName, 123});
    }
    SUBCASE("no names") {
        expected.clear();
    }

    auto hash = make_unique<FileHash>();
    hash->localSymbolTableHashes.retypecheckableSymbolHashes = expected;
    File src("test.rb", "# typed: true", File::Type::Normal);
    src.setFileHash(move(hash));
    auto bytes = Serializer::storeTree(src, {ast::MK::EmptyTree(), FileRef()}, baseline);
    if (expectSmallRecord) {
        // Even one 32-bit word per built-in would be much larger than the whole record.
        CHECK_LT(bytes.size(), baseline.size() * sizeof(uint32_t));
    }

    File dst("test.rb", "# typed: true", File::Type::Normal);
    REQUIRE(Serializer::loadTree(*gs, dst, bytes, baseline) != nullptr);
    REQUIRE(dst.getFileHash() != nullptr);
    CHECK(dst.getFileHash()->localSymbolTableHashes.retypecheckableSymbolHashes == expected);
}

TEST_CASE("Symbol flags") {
    Field::Flags fieldFlags;
    Method::Flags mflags;
    TypeParameter::Flags tpflags;
    ClassOrModule::Flags cmflags;
    // All unused bits should be zero, and all flags should default to false.
    CHECK_EQ(fieldFlags.serialize(), 0);
    CHECK_EQ(mflags.serialize(), 0);
    CHECK_EQ(tpflags.serialize(), 0);
    CHECK_EQ(cmflags.serialize(), 0);

    mflags.isAbstract = true;
    CHECK_NE(mflags.serialize(), 0);

    fieldFlags.isField = true;
    CHECK_NE(fieldFlags.serialize(), 0);

    tpflags.isContravariant = true;
    CHECK_NE(tpflags.serialize(), 0);

    cmflags.isAbstract = true;
    CHECK_NE(cmflags.serialize(), 0);

    // I wish I could check that the mask is correct.
    // https://stackoverflow.com/a/45837449 indicates it is possible to count the number of fields in a class, but it
    // requires a lot of shenanigans.
}
} // namespace sorbet::core::serialize
