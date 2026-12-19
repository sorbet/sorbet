#include "doctest/doctest.h"
// has to go first as it violates our requirements
#include "ast/Helpers.h"
#include "core/ErrorQueue.h"
#include "core/GlobalState.h"
#include "core/Unfreeze.h"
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
    CHECK_EQ(u.getU4(), 0);
    CHECK_EQ(u.getU4(), 0);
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
    p.putStr("\0\0\0\t\n\f\rНЯЯЯЯЯ");
    auto u = UnPickler::create(p.result(), *logger);
    CHECK_EQ(u.getStr(), "");
    CHECK_EQ(u.getStr(), "a");
    CHECK_EQ(u.getStr(), "aaaaa");
    CHECK_EQ(u.getStr(), "1");
    CHECK_EQ(u.getStr(), "Z");
    CHECK_EQ(u.getStr(), "НЯ");
    CHECK_EQ(u.getStr(), "\0\0\0\t\n\f\rНЯЯЯЯЯ");
}

TEST_CASE("Per-tree names are independent of the original name table") {
    auto errors = make_shared<ErrorQueue>(*logger, *logger);
    GlobalState writer(errors);
    GlobalState reader(errors);
    writer.initEmpty();
    reader.initEmpty();

    NameRef utf8;
    NameRef constant;
    NameRef unique;
    {
        UnfreezeNameTable unfreeze(writer);
        utf8 = writer.enterNameUTF8("TreeOnlyName");
        auto innerConstant = writer.enterNameConstant(utf8);
        unique = writer.freshNameUnique(UniqueNameKind::Struct, innerConstant, 42);
        constant = writer.enterNameConstant(unique);
    }
    {
        UnfreezeNameTable unfreeze(reader);
        CHECK_EQ(reader.enterNameUTF8("DifferentName").rawId(), utf8.rawId());
    }
    ast::Array::ENTRY_store elems;
    elems.emplace_back(ast::MK::UnresolvedConstant(LocOffsets{0, 1}, ast::MK::EmptyTree(), constant));
    elems.emplace_back(ast::MK::String(LocOffsets{0, 1}, utf8));
    elems.emplace_back(ast::MK::Symbol(LocOffsets{0, 1}, utf8));
    ast::ParsedFile tree{ast::MK::Array(LocOffsets{0, 1}, std::move(elems)), FileRef{}};
    File file("tree.rb", "1", File::Type::Normal);
    auto data = Serializer::storeTree(writer, file, tree);
    REQUIRE_FALSE(data.empty());

    File changed("tree.rb", "2", File::Type::Normal);
    CHECK_EQ(Serializer::loadTree(reader, changed, data), nullptr);
    CHECK_FALSE(reader.lookupNameUTF8("TreeOnlyName").exists());

    auto loadedTree = Serializer::loadTree(reader, file, data);
    auto loaded = ast::cast_tree<ast::Array>(loadedTree);
    REQUIRE(loaded);
    REQUIRE_EQ(loaded->elems.size(), 3);
    auto loadedUtf8 = reader.lookupNameUTF8("TreeOnlyName");
    REQUIRE(loadedUtf8.exists());
    CHECK_NE(loadedUtf8.rawId(), utf8.rawId());
    CHECK_EQ(ast::cast_tree_nonnull<ast::Literal>(loaded->elems[1]).asName(), loadedUtf8);
    CHECK_EQ(ast::cast_tree_nonnull<ast::Literal>(loaded->elems[2]).asName(), loadedUtf8);
    auto loadedConstant = ast::cast_tree_nonnull<ast::UnresolvedConstantLit>(loaded->elems[0]).cnst;
    auto loadedUnique = loadedConstant.dataCnst(reader)->original.dataUnique(reader);
    CHECK_EQ(loadedUnique->uniqueNameKind, UniqueNameKind::Struct);
    CHECK_EQ(loadedUnique->num, 42);
    CHECK_EQ(loadedUnique->original.dataCnst(reader)->original, loadedUtf8);
}

TEST_CASE("Null trees round trip through the cache format") {
    GlobalState gs(make_shared<ErrorQueue>(*logger, *logger));
    gs.initEmpty();
    File file("empty.rb", "", File::Type::Normal);
    ast::ParsedFile tree{nullptr, FileRef{}};

    const auto data = Serializer::storeTree(gs, file, tree);
    REQUIRE_FALSE(data.empty());
    CHECK_EQ(Serializer::loadTree(gs, file, data), nullptr);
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
