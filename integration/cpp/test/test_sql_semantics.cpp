// Explanatory / characterization tests that PIN the *current* SQL semantics of
// the engine along the parse -> plan -> execute -> storage chain, for the five
// scenarios that are easiest to misread when integrating:
//
//   1. nested field filtering (struct / "JSON"-like columns)
//   2. query immediately after UPDATE (autocommit visibility)
//   3. the same column before vs. after a hash index is created
//   4. write-then-read inside a transaction, and read after ROLLBACK
//   5. NULL / missing field / implicit type conversion
//
// Every assertion is grounded in the engine sources; citations are inline.
// Where a behavior is an engine *guarantee* we hard-REQUIRE it. Where it is
// only empirically observable and the author could not run it in the authoring
// environment (no C++ toolchain / no Docker available there), the assertion is
// tagged `VERIFY-ON-RUN` (best-effort expectation, confirm on a real build) or
// written as a `WARN`-based CHARACTERIZATION that always passes but prints the
// observed behavior into the Catch2 log so the real result is captured.
//
// Known engine gaps are asserted at their *current* behavior and annotated with
// the relevant roadmap finding number from docs/post-pr508-roadmap.md so the
// test flips loudly if/when the gap is fixed.
//
// Harness mirrors test_correctness_bugs.cpp: end-to-end SQL via
// dispatcher->execute_sql. cursor API: components/cursor/cursor.hpp
// (is_success/is_error/get_error/size/chunk_data); value API:
// components/types/logical_value.hpp (value<T>/is_null/children/type).

#include "test_config.hpp"

#include <catch2/catch.hpp>
#include <components/types/logical_value.hpp>
#include <components/types/types.hpp>
#include <core/operations_helper.hpp>

#include <string>

namespace {

    int find_column(const components::cursor::cursor_t& cur, std::string_view name) {
        const auto& chunk = cur.chunk_data();
        for (uint64_t i = 0; i < chunk.column_count(); ++i) {
            if (chunk.data[i].type().alias() == name) {
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    // Build a multi-row VALUES list "(0, 0), (1, 1), ... (n-1, n-1)" so we can
    // insert a deterministic key range without a giant literal.
    std::string pairs_0_to_n(int n) {
        std::string s;
        for (int i = 0; i < n; ++i) {
            if (i) {
                s += ", ";
            }
            s += "(" + std::to_string(i) + ", " + std::to_string(i) + ")";
        }
        return s;
    }

} // namespace

// ---------------------------------------------------------------------------
// 1. NESTED FIELD FILTERING (struct / "JSON"-like columns)
//
// What the chain does: the SQL transformer flattens a nested field access
// `(col).field` into a single get_field scalar column
// (components/sql/transformer/utils.hpp:212 "nested fields are flattened into a
// single column"; lowering at transform_select.cpp -> scalar_type::get_field).
// So projecting, ordering, and filtering on a struct sub-field all resolve to
// ordinary single-column expressions.
//
// GUARANTEED here: `(s.p).field` projection/filter/ORDER BY resolves; a
// reference to a field that does not exist is an ERROR (an absent field is NOT
// silently NULL on the typed/SQL path).
// KNOWN GAP: struct-field wildcard `(s.p).*` is unimplemented and must error
// with error_code_t::unimplemented_yet (corroborated by the committed
// test_correctness_bugs::star_prefix "struct field wildcard" section).
// ---------------------------------------------------------------------------
TEST_CASE("integration::cpp::sql_semantics::nested_field_filtering") {
    auto config = test_create_config("/tmp/test_sql_semantics/nested_field");
    test_clear_directory(config);
    config.disk.on = false;
    config.wal.on = false;
    test_spaces space(config);
    auto* dispatcher = space.dispatcher();

    {
        auto session = otterbrix::session_id_t();
        REQUIRE(dispatcher->execute_sql(session, "CREATE DATABASE t;")->is_success());
    }
    {
        auto session = otterbrix::session_id_t();
        REQUIRE(dispatcher->execute_sql(session, "CREATE TYPE p_t AS (px INT, py INT);")->is_success());
    }
    {
        auto session = otterbrix::session_id_t();
        REQUIRE(dispatcher->execute_sql(session, "CREATE TABLE t.s (id INT, p p_t);")->is_success());
    }
    {
        auto session = otterbrix::session_id_t();
        REQUIRE(dispatcher->execute_sql(session, "INSERT INTO t.s (id, p) VALUES (1, ROW(10, 20));")->is_success());
    }
    {
        auto session = otterbrix::session_id_t();
        REQUIRE(dispatcher->execute_sql(session, "INSERT INTO t.s (id, p) VALUES (2, ROW(30, 40));")->is_success());
    }

    SECTION("project a struct sub-field") {
        auto session = otterbrix::session_id_t();
        auto cur = dispatcher->execute_sql(session, "SELECT id, (s.p).px AS px FROM t.s s ORDER BY id;");
        INFO("nested project error: " << (cur->is_error() ? cur->get_error().what : "none"));
        REQUIRE(cur->is_success());
        REQUIRE(cur->size() == 2);
        int px = find_column(*cur, "px");
        // VERIFY-ON-RUN: nested-access alias/codegen — confirm the projected
        // column is named "px" and carries the inner INT values 10, 30.
        REQUIRE(px >= 0);
        REQUIRE(cur->chunk_data().value(static_cast<uint64_t>(px), 0).value<int32_t>() == 10);
        REQUIRE(cur->chunk_data().value(static_cast<uint64_t>(px), 1).value<int32_t>() == 30);
    }

    SECTION("filter on a struct sub-field") {
        auto session = otterbrix::session_id_t();
        auto cur = dispatcher->execute_sql(session, "SELECT id FROM t.s s WHERE (s.p).px = 10;");
        INFO("nested filter error: " << (cur->is_error() ? cur->get_error().what : "none"));
        REQUIRE(cur->is_success());
        REQUIRE(cur->size() == 1); // only id=1 has px=10
    }

    SECTION("ORDER BY a struct sub-field") {
        auto session = otterbrix::session_id_t();
        auto cur = dispatcher->execute_sql(session, "SELECT id FROM t.s s ORDER BY (s.p).px DESC;");
        INFO("nested order error: " << (cur->is_error() ? cur->get_error().what : "none"));
        REQUIRE(cur->is_success());
        REQUIRE(cur->size() == 2);
        // VERIFY-ON-RUN: DESC by inner px -> id=2 (px=30) first, then id=1 (px=10).
        REQUIRE(cur->chunk_data().value(0, 0).value<int32_t>() == 2);
        REQUIRE(cur->chunk_data().value(0, 1).value<int32_t>() == 1);
    }

    SECTION("reference to a NON-EXISTENT sub-field is an error (absent != NULL)") {
        auto session = otterbrix::session_id_t();
        auto cur = dispatcher->execute_sql(session, "SELECT (s.p).nope FROM t.s s;");
        INFO("missing-subfield error: " << (cur->is_error() ? cur->get_error().what : "none"));
        // GUARANTEED: an unknown field reference does not resolve to NULL; it
        // fails. (Exact error_code_t is not pinned here on purpose — only the
        // is_error contract is a guarantee.)
        REQUIRE(cur->is_error());
    }

    SECTION("struct-field wildcard (s.p).* is unimplemented and must error") {
        auto session = otterbrix::session_id_t();
        auto cur = dispatcher->execute_sql(session, "SELECT (s.p).* FROM t.s s;");
        INFO("struct.* error: " << (cur->is_error() ? cur->get_error().what : "none"));
        // KNOWN GAP (roadmap: struct.* wildcard out of scope). Same contract as
        // the committed test_correctness_bugs::star_prefix struct section. This
        // flips loudly if struct.* ever becomes supported.
        REQUIRE(cur->is_error());
        REQUIRE(cur->get_error().type == core::error_code_t::unimplemented_yet);
    }
}

// ---------------------------------------------------------------------------
// 2. QUERY IMMEDIATELY AFTER UPDATE (autocommit visibility)
//
// dispatcher->execute_sql is synchronous to the caller and, in autocommit mode
// (the default: one implicit commit node per statement, executor.cpp), returns
// only after the statement's MVCC version is committed. So a SELECT issued on a
// *fresh* session immediately after an UPDATE sees the updated values.
//
// GUARANTEED: read-after-write across autocommit statements is consistent.
// ---------------------------------------------------------------------------
TEST_CASE("integration::cpp::sql_semantics::update_then_read") {
    auto config = test_create_config("/tmp/test_sql_semantics/update_then_read");
    test_clear_directory(config);
    config.disk.on = false;
    config.wal.on = false;
    test_spaces space(config);
    auto* dispatcher = space.dispatcher();

    {
        auto session = otterbrix::session_id_t();
        REQUIRE(dispatcher->execute_sql(session, "CREATE DATABASE t;")->is_success());
    }
    {
        auto session = otterbrix::session_id_t();
        REQUIRE(dispatcher->execute_sql(session, "CREATE TABLE t.u (id INT, count INT);")->is_success());
    }
    {
        auto session = otterbrix::session_id_t();
        auto cur = dispatcher->execute_sql(session,
                                           "INSERT INTO t.u (id, count) VALUES (1,1),(2,2),(3,3),(4,4),(5,5);");
        REQUIRE(cur->is_success());
        REQUIRE(cur->size() == 5);
    }

    {
        auto session = otterbrix::session_id_t();
        REQUIRE(dispatcher->execute_sql(session, "UPDATE t.u SET count = 1000;")->is_success());
    }

    {
        auto session = otterbrix::session_id_t();
        auto cur = dispatcher->execute_sql(session, "SELECT * FROM t.u WHERE count = 1000;");
        INFO("post-update =1000 error: " << (cur->is_error() ? cur->get_error().what : "none"));
        REQUIRE(cur->is_success());
        REQUIRE(cur->size() == 5); // every row updated, immediately visible
    }
    {
        auto session = otterbrix::session_id_t();
        auto cur = dispatcher->execute_sql(session, "SELECT * FROM t.u WHERE count < 20;");
        INFO("post-update <20 error: " << (cur->is_error() ? cur->get_error().what : "none"));
        REQUIRE(cur->is_success());
        REQUIRE(cur->size() == 0); // all old small values are gone
    }
}

// ---------------------------------------------------------------------------
// 3. SAME COLUMN BEFORE vs. AFTER A HASH INDEX
//
// A secondary (hash) index is a query *accelerator*, never a result modifier:
// the index path and the scan path must return identical row sets for every
// predicate (the committed index suite asserts scan==index for
// eq/gt/lt/ne/gte/lte). This test captures the result of each predicate BEFORE
// the index exists and REQUIRES the identical result AFTER CREATE INDEX.
//
// GUARANTEED: creating/dropping an index does not change query results.
// KNOWN GAP (doc-level, not triggered here): the DISK hash index returns
// row_ids without re-validating them, so after a compaction that reuses a
// compacted row_id the disk-hash path can surface a wrong row
// (disk_hash_single_field_index.cpp:62-68; roadmap F8). This requires
// storage='disk' + a compaction cycle to observe and is documented in
// docs/sql-semantics.md rather than asserted here.
// ---------------------------------------------------------------------------
TEST_CASE("integration::cpp::sql_semantics::hash_index_same_results") {
    auto config = test_create_config("/tmp/test_sql_semantics/hash_index");
    test_clear_directory(config);
    // Use engine defaults (matches the committed CREATE INDEX e2e tests in
    // test_sql_features); do NOT force in-memory here.
    test_spaces space(config);
    auto* dispatcher = space.dispatcher();

    {
        auto session = otterbrix::session_id_t();
        REQUIRE(dispatcher->execute_sql(session, "CREATE DATABASE t;")->is_success());
    }
    {
        auto session = otterbrix::session_id_t();
        REQUIRE(dispatcher->execute_sql(session, "CREATE TABLE t.h (id INT, count INT);")->is_success());
    }
    {
        auto session = otterbrix::session_id_t();
        const std::string sql = "INSERT INTO t.h (id, count) VALUES " + pairs_0_to_n(30) + ";";
        auto cur = dispatcher->execute_sql(session, sql);
        REQUIRE(cur->is_success());
        REQUIRE(cur->size() == 30);
    }

    const char* predicates[] = {
        "SELECT * FROM t.h WHERE count = 10;",
        "SELECT * FROM t.h WHERE count > 10;",
        "SELECT * FROM t.h WHERE count < 10;",
        "SELECT * FROM t.h WHERE count <> 10;",
        "SELECT * FROM t.h WHERE count >= 10;",
        "SELECT * FROM t.h WHERE count <= 10;",
    };
    // Expected over keys 0..29: =10 ->1, >10 ->19, <10 ->10, <>10 ->29,
    // >=10 ->20, <=10 ->11.
    const std::size_t expected[] = {1, 19, 10, 29, 20, 11};

    std::size_t before[6];
    for (int i = 0; i < 6; ++i) {
        auto session = otterbrix::session_id_t();
        auto cur = dispatcher->execute_sql(session, predicates[i]);
        INFO("pre-index predicate[" << i << "] error: " << (cur->is_error() ? cur->get_error().what : "none"));
        REQUIRE(cur->is_success());
        before[i] = cur->size();
        REQUIRE(before[i] == expected[i]);
    }

    {
        auto session = otterbrix::session_id_t();
        auto cur = dispatcher->execute_sql(session, "CREATE INDEX idx_count ON t.h (count);");
        INFO("create index error: " << (cur->is_error() ? cur->get_error().what : "none"));
        REQUIRE(cur->is_success());
    }

    for (int i = 0; i < 6; ++i) {
        auto session = otterbrix::session_id_t();
        auto cur = dispatcher->execute_sql(session, predicates[i]);
        INFO("post-index predicate[" << i << "] error: " << (cur->is_error() ? cur->get_error().what : "none"));
        REQUIRE(cur->is_success());
        // GUARANTEED: identical to the pre-index result for the same predicate.
        REQUIRE(cur->size() == before[i]);
    }
}

// ---------------------------------------------------------------------------
// 4. WRITE-THEN-READ INSIDE A TRANSACTION, AND READ AFTER ROLLBACK
//
// Transactions are pure MVCC, keyed by session_id_t. Multiple statements share
// a transaction by reusing ONE session_id_t across BEGIN ... COMMIT/ROLLBACK
// (execute_sql runs only the first statement of a string, so each step is a
// separate call). WAL is redo-only; ROLLBACK is version invisibility, not undo.
//
// GUARANTEED (all corroborated by committed e2e tests in test_sql_features /
// test_persistence):
//   * read-your-own-writes: a SELECT inside the txn sees the txn's own
//     uncommitted INSERT (self-write rule).
//   * COMMIT publishes; ROLLBACK makes the writes invisible to everyone.
//   * DDL inside a txn is FULLY TRANSACTIONAL (not rejected): CREATE TABLE
//     inside BEGIN is self-write-visible and is discarded by ROLLBACK /
//     published by COMMIT. (This supersedes the older roadmap note that said
//     "DDL not allowed inside a transaction block".)
//   * ROLLBACK leaves a secondary index consistent (no lingering entries):
//     inserted-then-rolled-back rows are absent via the index path.
// NOT SUPPORTED: SAVEPOINT / RELEASE / ROLLBACK TO -> runtime error
//   (transform_transaction.cpp returns nullptr for these).
// ---------------------------------------------------------------------------
TEST_CASE("integration::cpp::sql_semantics::transaction_write_then_read") {
    auto config = test_create_config("/tmp/test_sql_semantics/txn");
    test_clear_directory(config);
    // Engine defaults (matches the committed transaction e2e tests).
    test_spaces space(config);
    auto* dispatcher = space.dispatcher();

    {
        auto session = otterbrix::session_id_t();
        REQUIRE(dispatcher->execute_sql(session, "CREATE DATABASE t;")->is_success());
    }
    {
        auto session = otterbrix::session_id_t();
        REQUIRE(dispatcher->execute_sql(session, "CREATE TABLE t.acct (name STRING, bal BIGINT);")->is_success());
    }

    SECTION("read-your-own-writes, then ROLLBACK hides them") {
        auto session = otterbrix::session_id_t(); // ONE session for the whole txn
        REQUIRE(dispatcher->execute_sql(session, "BEGIN;")->is_success());
        REQUIRE(dispatcher->execute_sql(session, "INSERT INTO t.acct (name, bal) VALUES ('alice', 10);")->is_success());

        // Same session, before COMMIT: the txn sees its own write.
        {
            auto cur = dispatcher->execute_sql(session, "SELECT * FROM t.acct;");
            INFO("in-txn self read error: " << (cur->is_error() ? cur->get_error().what : "none"));
            REQUIRE(cur->is_success());
            // VERIFY-ON-RUN: read-your-own-writes count (expected 1).
            REQUIRE(cur->size() == 1);
        }

        REQUIRE(dispatcher->execute_sql(session, "ROLLBACK;")->is_success());

        // A fresh session after ROLLBACK sees nothing.
        {
            auto fresh = otterbrix::session_id_t();
            auto cur = dispatcher->execute_sql(fresh, "SELECT * FROM t.acct;");
            REQUIRE(cur->is_success());
            REQUIRE(cur->size() == 0); // GUARANTEED: rolled-back write invisible
        }
    }

    SECTION("COMMIT publishes the writes") {
        auto session = otterbrix::session_id_t();
        REQUIRE(dispatcher->execute_sql(session, "BEGIN;")->is_success());
        REQUIRE(dispatcher->execute_sql(session, "INSERT INTO t.acct (name, bal) VALUES ('bob', 20);")->is_success());
        REQUIRE(dispatcher->execute_sql(session, "COMMIT;")->is_success());

        auto fresh = otterbrix::session_id_t();
        auto cur = dispatcher->execute_sql(fresh, "SELECT * FROM t.acct WHERE name = 'bob';");
        REQUIRE(cur->is_success());
        REQUIRE(cur->size() == 1); // GUARANTEED: committed write visible
    }

    SECTION("ROLLBACK keeps a secondary index consistent") {
        {
            auto session = otterbrix::session_id_t();
            REQUIRE(dispatcher->execute_sql(session, "CREATE INDEX idx_bal ON t.acct (bal);")->is_success());
        }
        // BEGIN; INSERT indexed rows; ROLLBACK (one shared session).
        {
            auto session = otterbrix::session_id_t();
            REQUIRE(dispatcher->execute_sql(session, "BEGIN;")->is_success());
            REQUIRE(
                dispatcher->execute_sql(session, "INSERT INTO t.acct (name, bal) VALUES ('c', 100), ('d', 200);")
                    ->is_success());
            REQUIRE(dispatcher->execute_sql(session, "ROLLBACK;")->is_success());
        }
        // Index path must NOT surface the rolled-back rows (no lingering
        // PENDING index entries). roadmap follow-up on revert_insert is, at the
        // SQL-observable level, clean per test_sql_features.
        {
            auto fresh = otterbrix::session_id_t();
            auto cur = dispatcher->execute_sql(fresh, "SELECT * FROM t.acct WHERE bal = 100;");
            REQUIRE(cur->is_success());
            REQUIRE(cur->size() == 0); // GUARANTEED: rolled back, index agrees
        }
    }

    SECTION("DDL inside a transaction is transactional, not rejected") {
        auto session = otterbrix::session_id_t();
        REQUIRE(dispatcher->execute_sql(session, "BEGIN;")->is_success());
        // CREATE TABLE inside the txn SUCCEEDS (defers publish to COMMIT).
        auto ddl = dispatcher->execute_sql(session, "CREATE TABLE t.tmp_in_txn (id BIGINT);");
        INFO("DDL-in-txn error: " << (ddl->is_error() ? ddl->get_error().what : "none"));
        REQUIRE(ddl->is_success()); // GUARANTEED current behavior (supersedes stale roadmap note)
        // Self-write visible: INSERT + SELECT into the just-created table work.
        REQUIRE(dispatcher->execute_sql(session, "INSERT INTO t.tmp_in_txn (id) VALUES (1), (2);")->is_success());
        {
            auto cur = dispatcher->execute_sql(session, "SELECT * FROM t.tmp_in_txn;");
            REQUIRE(cur->is_success());
            REQUIRE(cur->size() == 2);
        }
        REQUIRE(dispatcher->execute_sql(session, "ROLLBACK;")->is_success());
        // After ROLLBACK the whole unit (table + rows) is discarded.
        {
            auto fresh = otterbrix::session_id_t();
            auto cur = dispatcher->execute_sql(fresh, "SELECT * FROM t.tmp_in_txn;");
            REQUIRE(cur->is_error()); // table was never published
        }
    }

    SECTION("SAVEPOINT is not supported") {
        auto session = otterbrix::session_id_t();
        REQUIRE(dispatcher->execute_sql(session, "BEGIN;")->is_success());
        auto cur = dispatcher->execute_sql(session, "SAVEPOINT sp1;");
        INFO("savepoint outcome: " << (cur->is_error() ? cur->get_error().what : "(success?)"));
        // GUARANTEED: transform_transaction.cpp lowers SAVEPOINT to nullptr ->
        // the statement does not execute as a real savepoint. Pin "not a
        // success path"; flips loudly if savepoints are ever implemented.
        REQUIRE(cur->is_error());
        // best-effort cleanup: end the open transaction
        dispatcher->execute_sql(session, "ROLLBACK;");
    }
}

// ---------------------------------------------------------------------------
// 5. NULL / MISSING FIELD / IMPLICIT TYPE CONVERSION
//
// NULL representation: an Arrow-style validity bitmap; there is no separate
// "missing/absent" value type (components/types/types.hpp has physical_type::NA
// and logical_type::NA but no MISSING). On the typed/SQL path a reference to a
// column/field that does not exist is an ERROR, not a NULL (see scenario 1).
//
// GUARANTEED: SQL three-valued logic — a row whose predicate column is NULL
// satisfies neither `= x` nor `<> x`; only `IS NULL` / `IS NOT NULL` classify
// NULLs. A selected NULL cell reports is_null() == true.
//
// CHARACTERIZATION (not a guarantee): implicit cross-type comparison of an INT
// column against a string/float literal. promote_type returns NA for
// string+numeric (types.hpp:320), so coercion is not obviously defined; the
// observed outcome is printed via WARN and must be confirmed on a real build
// before being hardened.
// ---------------------------------------------------------------------------
TEST_CASE("integration::cpp::sql_semantics::null_missing_and_conversion") {
    auto config = test_create_config("/tmp/test_sql_semantics/null_missing");
    test_clear_directory(config);
    config.disk.on = false;
    config.wal.on = false;
    test_spaces space(config);
    auto* dispatcher = space.dispatcher();

    {
        auto session = otterbrix::session_id_t();
        REQUIRE(dispatcher->execute_sql(session, "CREATE DATABASE t;")->is_success());
    }
    {
        auto session = otterbrix::session_id_t();
        REQUIRE(dispatcher->execute_sql(session, "CREATE TABLE t.n (id INT, b INT);")->is_success());
    }
    // Rows: (1,NULL),(2,5),(3,NULL),(4,7)  -> two NULLs, two non-NULLs.
    {
        auto session = otterbrix::session_id_t();
        auto cur =
            dispatcher->execute_sql(session, "INSERT INTO t.n (id, b) VALUES (1, NULL),(2, 5),(3, NULL),(4, 7);");
        INFO("insert-with-null error: " << (cur->is_error() ? cur->get_error().what : "none"));
        REQUIRE(cur->is_success());
        REQUIRE(cur->size() == 4);
    }

    SECTION("three-valued logic: NULL satisfies neither = nor <>") {
        {
            auto session = otterbrix::session_id_t();
            auto cur = dispatcher->execute_sql(session, "SELECT id FROM t.n WHERE b = 5;");
            REQUIRE(cur->is_success());
            REQUIRE(cur->size() == 1); // only id=2
        }
        {
            auto session = otterbrix::session_id_t();
            auto cur = dispatcher->execute_sql(session, "SELECT id FROM t.n WHERE b <> 5;");
            INFO("b<>5 error: " << (cur->is_error() ? cur->get_error().what : "none"));
            REQUIRE(cur->is_success());
            // VERIFY-ON-RUN: 3VL excludes the two NULL rows -> only id=4 (b=7).
            // If this returns 3, the engine is treating NULL<>5 as TRUE (a bug).
            REQUIRE(cur->size() == 1);
        }
    }

    SECTION("IS NULL / IS NOT NULL classify the NULLs") {
        {
            auto session = otterbrix::session_id_t();
            auto cur = dispatcher->execute_sql(session, "SELECT id FROM t.n WHERE b IS NULL;");
            INFO("IS NULL error: " << (cur->is_error() ? cur->get_error().what : "none"));
            REQUIRE(cur->is_success());
            REQUIRE(cur->size() == 2); // id=1, id=3
        }
        {
            auto session = otterbrix::session_id_t();
            auto cur = dispatcher->execute_sql(session, "SELECT id FROM t.n WHERE b IS NOT NULL;");
            REQUIRE(cur->is_success());
            REQUIRE(cur->size() == 2); // id=2, id=4
        }
    }

    SECTION("a selected NULL cell reports is_null()") {
        auto session = otterbrix::session_id_t();
        auto cur = dispatcher->execute_sql(session, "SELECT b FROM t.n WHERE id = 1;");
        INFO("select null cell error: " << (cur->is_error() ? cur->get_error().what : "none"));
        REQUIRE(cur->is_success());
        REQUIRE(cur->size() == 1);
        // VERIFY-ON-RUN: the single b value for id=1 is NULL.
        REQUIRE(cur->chunk_data().value(0, 0).is_null());
    }

    SECTION("reference to a column that does not exist is an error (missing != NULL)") {
        auto session = otterbrix::session_id_t();
        auto cur = dispatcher->execute_sql(session, "SELECT nope FROM t.n;");
        INFO("missing-column error: " << (cur->is_error() ? cur->get_error().what : "none"));
        REQUIRE(cur->is_error()); // GUARANTEED: absent column is not silently NULL
    }

    SECTION("CHARACTERIZATION: implicit cross-type comparison (confirm on run)") {
        // INT column vs STRING literal.
        {
            auto session = otterbrix::session_id_t();
            auto cur = dispatcher->execute_sql(session, "SELECT id FROM t.n WHERE b = '5';");
            WARN("b = '5' (INT vs STRING literal): success="
                 << cur->is_success() << " size=" << (cur->is_success() ? cur->size() : 0)
                 << " error=" << (cur->is_error() ? cur->get_error().what : ""));
            // No hard REQUIRE: this is a characterization. Expected on run is
            // EITHER coercion (success, size 1) OR comparison_failure
            // (is_error). Harden once the real behavior is observed.
        }
        // INT column vs FLOAT literal.
        {
            auto session = otterbrix::session_id_t();
            auto cur = dispatcher->execute_sql(session, "SELECT id FROM t.n WHERE b = 5.0;");
            WARN("b = 5.0 (INT vs FLOAT literal): success="
                 << cur->is_success() << " size=" << (cur->is_success() ? cur->size() : 0)
                 << " error=" << (cur->is_error() ? cur->get_error().what : ""));
        }
    }
}

// ---------------------------------------------------------------------------
// 6. ENUM STRING PREDICATE (cross-file contradiction -> pin the live behavior)
//
// test_collection_sql.cpp carries a stale TODO claiming `WHERE enum='label'`
// returns 0 rows and needs a JOIN/ordinal workaround. The COMMITTED
// test_correctness_bugs::enum_scan_predicate (SECTION 6a) instead asserts
// `WHERE kind='even'` -> 2 rows. We pin the corroborated (committed) behavior
// and tag it VERIFY-ON-RUN; if the scan-pushed string->ENUM compare regresses
// to 0 rows this flips loudly.
// ---------------------------------------------------------------------------
TEST_CASE("integration::cpp::sql_semantics::enum_string_predicate") {
    auto config = test_create_config("/tmp/test_sql_semantics/enum_pred");
    test_clear_directory(config);
    config.disk.on = false;
    config.wal.on = false;
    test_spaces space(config);
    auto* dispatcher = space.dispatcher();

    {
        auto session = otterbrix::session_id_t();
        REQUIRE(dispatcher->execute_sql(session, "CREATE DATABASE t;")->is_success());
    }
    {
        auto session = otterbrix::session_id_t();
        REQUIRE(dispatcher->execute_sql(session, "CREATE TYPE oddness_t AS ENUM('even','odd');")->is_success());
    }
    {
        auto session = otterbrix::session_id_t();
        REQUIRE(dispatcher->execute_sql(session, "CREATE TABLE t.e (n INT, kind oddness_t);")->is_success());
    }
    {
        auto session = otterbrix::session_id_t();
        REQUIRE(dispatcher
                    ->execute_sql(session, "INSERT INTO t.e (n, kind) VALUES (1,'odd'),(2,'even'),(3,'odd'),(4,'even');")
                    ->is_success());
    }

    SECTION("string predicate against ENUM column") {
        auto session = otterbrix::session_id_t();
        auto cur = dispatcher->execute_sql(session, "SELECT * FROM t.e WHERE kind = 'even';");
        INFO("enum='even' error: " << (cur->is_error() ? cur->get_error().what : "none"));
        REQUIRE(cur->is_success());
        // VERIFY-ON-RUN: corroborated by committed correctness_bugs 6a -> 2.
        // (Stale test_collection_sql TODO claims 0; if you observe 0, the
        // scan-push string->ENUM compare has regressed.)
        REQUIRE(cur->size() == 2);
    }

    SECTION("ordinal predicate baseline") {
        auto session = otterbrix::session_id_t();
        auto cur = dispatcher->execute_sql(session, "SELECT * FROM t.e WHERE kind = 0;");
        INFO("enum=0 error: " << (cur->is_error() ? cur->get_error().what : "none"));
        REQUIRE(cur->is_success());
        REQUIRE(cur->size() == 2); // ordinal 0 == 'even'
    }

    SECTION("invalid ENUM label must error") {
        auto session = otterbrix::session_id_t();
        auto cur = dispatcher->execute_sql(session, "SELECT * FROM t.e WHERE kind = 'invalid_xyz';");
        INFO("enum invalid error: " << (cur->is_error() ? cur->get_error().what : "none"));
        REQUIRE(cur->is_error());
    }
}
