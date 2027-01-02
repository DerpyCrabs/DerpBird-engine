/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/ByteBuffer.h>
#include <AK/Vector.h>
#include <LibDatabase/Database.h>
#include <LibTest/TestCase.h>
#include <LibWebView/IndexedDBStore.h>
#include <LibWebView/StorageJar.h>

namespace {

struct Row {
    ByteBuffer database;
    u64 store { 0 };
    ByteBuffer key;
    ByteBuffer value;
    ByteBuffer index_keys;
};

struct Rows {
    Vector<ByteBuffer> database_names;
    Vector<ByteBuffer> metadata;
    Vector<Row> records;
};

}

static ReadonlyBytes bytes(StringView string)
{
    return string.bytes();
}

static Rows load(WebView::IndexedDBStore& store, StringView storage_key)
{
    Rows rows;
    store.load(
        storage_key,
        [&](ReadonlyBytes name, ReadonlyBytes metadata) {
            rows.database_names.append(MUST(ByteBuffer::copy(name)));
            rows.metadata.append(MUST(ByteBuffer::copy(metadata)));
        },
        [&](ReadonlyBytes database, u64 object_store, ReadonlyBytes key, ReadonlyBytes value, ReadonlyBytes index_keys) {
            rows.records.append({ MUST(ByteBuffer::copy(database)), object_store, MUST(ByteBuffer::copy(key)), MUST(ByteBuffer::copy(value)), MUST(ByteBuffer::copy(index_keys)) });
        });
    return rows;
}

static void write_database(WebView::IndexedDBStore& store, StringView storage_key, StringView database)
{
    store.begin_write(storage_key, bytes(database));
    store.put_metadata(bytes("shape"sv));
    store.put_record(1, bytes("a"sv), bytes("first"sv), bytes("index keys"sv));
    store.put_record(1, bytes("b"sv), bytes("second"sv), bytes(""sv));
    store.put_record(2, bytes("a"sv), bytes("other store"sv), bytes(""sv));
    store.end_write(false);
}

TEST_CASE(legacy_snapshot_migration_is_resumable_and_preserves_rows)
{
    for (auto version : { 3, 4 }) {
        auto database = TRY_OR_FAIL(Database::Database::create_memory_backed());
        TRY_OR_FAIL(database->execute_raw(R"#(
            CREATE TABLE SchemaVersions (store TEXT PRIMARY KEY, version INTEGER NOT NULL);
            CREATE TABLE IndexedDBDatabases (storage_key TEXT, database_name BLOB, snapshot BLOB, last_access_time INTEGER);
            INSERT INTO IndexedDBDatabases VALUES ('https://example.com', X'7800', X'', 9);
            INSERT INTO IndexedDBDatabases VALUES ('https://unknown.example', X'7900', X'010203', 10);
        )#"));
        // The same store A with a single record ("x", [0x10, 0x2a]), either
        // embedded in the database or persisted in a separate frame.
        if (version == 3) {
            TRY_OR_FAIL(database->execute_raw(R"#(
                INSERT INTO SchemaVersions VALUES ('WebStorage', 3);
                INSERT INTO IndexedDBDatabases VALUES ('https://example.com', X'', X'4944420001070000000000000001000000010000004100000000000000000000010000000201000000780002000000102a00000000', 123);
            )#"));
        } else {
            TRY_OR_FAIL(database->execute_raw(R"#(
                INSERT INTO SchemaVersions VALUES ('WebStorage', 4);
                CREATE TABLE IndexedDBStores (storage_key TEXT, database_name BLOB, name BLOB, data BLOB);
                INSERT INTO IndexedDBDatabases VALUES ('https://example.com', X'', X'4944420002070000000000000001000000', 123);
                INSERT INTO IndexedDBStores VALUES ('https://example.com', X'', X'4100', X'010000004100000000000000000000010000000201000000780002000000102a00000000');
            )#"));
        }
        EXPECT_EQ(TRY_OR_FAIL(WebView::StorageJar::migrate_schema(*database)), Database::MigrationOutcome::Success);
        EXPECT(TRY_OR_FAIL(database->table_exists("DerpBirdLegacyIndexedDBDatabases"sv)));
        // Simulate a failed write after creating the new schema, then retry startup.
        TRY_OR_FAIL(database->execute_raw(R"#(
            CREATE TABLE IndexedDBDatabases (storage_key TEXT, name BLOB, metadata BLOB, last_write INTEGER);
            CREATE TRIGGER reject_import BEFORE INSERT ON IndexedDBDatabases BEGIN SELECT RAISE(ABORT, 'rejected'); END;
        )#"));
        EXPECT(WebView::IndexedDBStore::migrate_schema(*database).is_error());
        EXPECT(TRY_OR_FAIL(database->table_exists("DerpBirdLegacyIndexedDBDatabases"sv)));
        EXPECT(!TRY_OR_FAIL(database->schema_version("IndexedDB"sv)).has_value());
        TRY_OR_FAIL(database->execute_raw("DROP TABLE IndexedDBDatabases;"));
        EXPECT_EQ(TRY_OR_FAIL(WebView::StorageJar::migrate_schema(*database)), Database::MigrationOutcome::Success);
        EXPECT_EQ(TRY_OR_FAIL(WebView::IndexedDBStore::migrate_schema(*database)), Database::MigrationOutcome::Success);
        EXPECT(!TRY_OR_FAIL(database->table_exists("DerpBirdLegacyIndexedDBDatabases"sv)));
        EXPECT(!TRY_OR_FAIL(database->table_exists("DerpBirdLegacyIndexedDBStores"sv)));
        auto store = TRY_OR_FAIL(WebView::IndexedDBStore::create(*database));
        auto rows = load(*store, "https://example.com"sv);
        EXPECT_EQ(rows.database_names.size(), 1u);
        EXPECT_EQ(rows.records.size(), 1u);
        if (rows.records.size() == 1)
            EXPECT_EQ(rows.records[0].value.bytes(), bytes("\x10\x2a"sv));
        EXPECT_EQ(load(*store, "https://unknown.example"sv).metadata.size(), 1u);
        EXPECT_EQ(store->storage_keys_written_since(UnixDateTime::from_milliseconds_since_epoch(123)).size(), 1u);
        EXPECT(store->storage_keys_written_since(UnixDateTime::from_milliseconds_since_epoch(124)).is_empty());
    }
}

TEST_CASE(rows_outlive_the_store_that_wrote_them)
{
    auto database = TRY_OR_FAIL(Database::Database::create_memory_backed());
    EXPECT_EQ(TRY_OR_FAIL(WebView::IndexedDBStore::migrate_schema(*database)), Database::MigrationOutcome::Success);

    {
        auto store = TRY_OR_FAIL(WebView::IndexedDBStore::create(*database));
        write_database(*store, "https://example.com"sv, "db"sv);
        write_database(*store, "https://other.example"sv, "db"sv);

        store->begin_write("https://example.com"sv, bytes("db"sv));
        store->put_record(1, bytes("a"sv), bytes("replaced"sv), bytes(""sv));
        store->delete_record(1, bytes("b"sv));
        store->end_write(false);
    }

    auto store = TRY_OR_FAIL(WebView::IndexedDBStore::create(*database));
    auto rows = load(*store, "https://example.com"sv);
    EXPECT_EQ(rows.database_names.size(), 1u);
    EXPECT_EQ(rows.database_names[0].bytes(), bytes("db"sv));
    EXPECT_EQ(rows.metadata[0].bytes(), bytes("shape"sv));
    EXPECT_EQ(rows.records.size(), 2u);
    for (auto const& record : rows.records) {
        EXPECT_EQ(record.key.bytes(), bytes("a"sv));
        EXPECT_EQ(record.value.bytes(), bytes(record.store == 1 ? "replaced"sv : "other store"sv));
    }

    EXPECT_EQ(load(*store, "https://other.example"sv).records.size(), 3u);
    EXPECT_EQ(load(*store, "https://nowhere.example"sv).database_names.size(), 0u);
}

TEST_CASE(deleting_an_object_store_or_a_database_drops_its_rows)
{
    auto database = TRY_OR_FAIL(Database::Database::create_memory_backed());
    EXPECT_EQ(TRY_OR_FAIL(WebView::IndexedDBStore::migrate_schema(*database)), Database::MigrationOutcome::Success);
    auto store = TRY_OR_FAIL(WebView::IndexedDBStore::create(*database));
    write_database(*store, "https://example.com"sv, "db"sv);
    write_database(*store, "https://example.com"sv, "kept"sv);

    store->begin_write("https://example.com"sv, bytes("db"sv));
    store->delete_store(1);
    store->end_write(false);
    auto rows = load(*store, "https://example.com"sv);
    EXPECT_EQ(rows.records.size(), 4u);
    for (auto const& record : rows.records)
        EXPECT(record.database.bytes() == bytes("kept"sv) || record.store == 2);

    store->begin_write("https://example.com"sv, bytes("db"sv));
    store->delete_database();
    store->end_write(false);
    rows = load(*store, "https://example.com"sv);
    EXPECT_EQ(rows.database_names.size(), 1u);
    EXPECT_EQ(rows.database_names[0].bytes(), bytes("kept"sv));
    EXPECT_EQ(rows.records.size(), 3u);
}

TEST_CASE(newer_indexed_db_schema_reports_database_too_new)
{
    auto database = TRY_OR_FAIL(Database::Database::create_memory_backed());

    TRY_OR_FAIL(database->execute_raw("CREATE TABLE SchemaVersions (store TEXT PRIMARY KEY, version INTEGER NOT NULL);"));
    TRY_OR_FAIL(database->execute_raw("INSERT INTO SchemaVersions (store, version) VALUES ('IndexedDB', 99);"));

    EXPECT_EQ(TRY_OR_FAIL(WebView::IndexedDBStore::migrate_schema(*database)), Database::MigrationOutcome::DatabaseTooNew);
}

TEST_CASE(clearing_site_data_finds_and_deletes_the_storage_keys_written_since)
{
    auto database = TRY_OR_FAIL(Database::Database::create_memory_backed());
    EXPECT_EQ(TRY_OR_FAIL(WebView::IndexedDBStore::migrate_schema(*database)), Database::MigrationOutcome::Success);
    auto store = TRY_OR_FAIL(WebView::IndexedDBStore::create(*database));

    auto before = UnixDateTime::now();
    write_database(*store, "https://example.com"sv, "db"sv);
    write_database(*store, "https://other.example"sv, "db"sv);

    auto storage_keys = store->storage_keys_written_since(before);
    EXPECT_EQ(storage_keys.size(), 2u);
    EXPECT(store->storage_keys_written_since(UnixDateTime::now() + AK::Duration::from_seconds(60)).is_empty());

    auto sizes = store->estimate_size_written_since(before);
    EXPECT(sizes.total > 0);
    EXPECT_EQ(sizes.since_requested_time, sizes.total);

    store->delete_storage_key("https://example.com"sv);
    EXPECT_EQ(load(*store, "https://example.com"sv).database_names.size(), 0u);
    EXPECT_EQ(load(*store, "https://example.com"sv).records.size(), 0u);
    EXPECT_EQ(load(*store, "https://other.example"sv).records.size(), 3u);
    EXPECT_EQ(store->storage_keys_written_since(before), Vector<String> { "https://other.example"_string });
    EXPECT(store->estimate_size_written_since(before).total < sizes.total);
}

TEST_CASE(a_durable_write_is_stored_like_any_other)
{
    auto database = TRY_OR_FAIL(Database::Database::create_memory_backed());
    EXPECT_EQ(TRY_OR_FAIL(WebView::IndexedDBStore::migrate_schema(*database)), Database::MigrationOutcome::Success);
    auto store = TRY_OR_FAIL(WebView::IndexedDBStore::create(*database));
    store->begin_write("https://example.com"sv, bytes("db"sv));
    store->put_metadata(bytes("shape"sv));
    EXPECT(store->end_write(true));

    size_t databases = 0;
    EXPECT(store->load("https://example.com"sv, [&](ReadonlyBytes, ReadonlyBytes metadata) { EXPECT_EQ(StringView { metadata }, "shape"sv); ++databases; }, [&](auto...) { }));
    EXPECT_EQ(databases, 1u);
}
