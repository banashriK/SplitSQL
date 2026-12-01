/**
 * @file q19.cpp
 * @brief Implement TPCH query 19
 * @date 2024-08-12
 *
 * Equivalent SQL:
 *
 * select
 *  sum(l_extendedprice * (1 - l_discount) ) as revenue
 * from
 * 	lineitem,
 * 	part
 * where
 * 	(
 * 		p_partkey = l_partkey
 * 		and p_brand = ‘[BRAND1]’
 * 		and p_container in ( ‘SM CASE’, ‘SM BOX’, ‘SM PACK’, ‘SM PKG’)
 * 		and l_quantity >= [QUANTITY1] and l_quantity <= [QUANTITY1] + 10
 * 		and p_size between 1 and 5
 * 		and l_shipmode in (‘AIR’, ‘AIR REG’)
 * 		and l_shipinstruct = ‘DELIVER IN PERSON’
 * 	)
 * 	or
 * 	(
 * 		p_partkey = l_partkey
 * 		and p_brand = ‘[BRAND2]’
 * 		and p_container in (‘MED BAG’, ‘MED BOX’, ‘MED PKG’, ‘MED PACK’)
 * 		and l_quantity >= [QUANTITY2] and l_quantity <= [QUANTITY2] + 10
 * 		and p_size between 1 and 10
 * 		and l_shipmode in (‘AIR’, ‘AIR REG’)
 * 		and l_shipinstruct = ‘DELIVER IN PERSON’
 * 	)
 * 	or
 * 	(
 * 		p_partkey = l_partkey
 * 		and p_brand = ‘[BRAND3]’
 * 		and p_container in ( ‘LG CASE’, ‘LG BOX’, ‘LG PACK’, ‘LG PKG’)
 * 		and l_quantity >= [QUANTITY3] and l_quantity <= [QUANTITY3] + 10
 * 		and p_size between 1 and 15
 * 		and l_shipmode in (‘AIR’, ‘AIR REG’)
 * 		and l_shipinstruct = ‘DELIVER IN PERSON’
 * 	);
 *
 */

#include "orq.h"
#include "profiling/stopwatch.h"
#include "tpch_dbgen.h"

// #define PRINT_TABLES

// #define QUERY_PROFILE

#ifndef PRINT_TABLES
#define print_table(...)
#endif

using namespace orq::aggregators;

using T = int64_t;

using A = ASharedVector<T>;
using B = BSharedVector<T>;

int main(int argc, char** argv) {
    orq_init(argc, argv);
    auto pid = runTime->getPartyID();

    auto sf = runTime->getArg<float>("test-size", "r", 0.1);

    const int BRAND1 = 5, BRAND2 = 12, BRAND3 = 24;
    const int QUANTITY1 = 8, QUANTITY2 = 19, QUANTITY3 = 22;

    sqlite3* sqlite_db = nullptr;
#ifndef QUERY_PROFILE
    if (pid == 0) {
        int err = sqlite3_open(NULL, &sqlite_db);
        if (err) {
            throw std::runtime_error(sqlite3_errmsg(sqlite_db));
        }
    }
#endif

    ////////////////////////////////////////////////////////////////
    // Database Initialization

    auto db = TPCDatabase<T>(sf, sqlite_db);

    single_cout("Q19 SF " << db.scaleFactor);

    ////////////////////////////////////////////////////////////////
    // Query

    auto L = db.getLineitemTable();
    auto P = db.getPartTable();

    // The lineitem table carries quantity in both encodings: take the Boolean one, which the
    // range checks need, instead of converting the arithmetic one after the join.
    L.project(
        {"[ShipMode]", "[ShipInstruct]", "[PartKey]", "ExtendedPrice", "Discount", "[Quantity]"});
    P.project({"[Size]", "[PartKey]", "[Brand]", "[Container]"});

    stopwatch::timepoint("Start");
    stopwatch::profile_init();

    // Common Filters: shipmode == AIR + shipinstruct == DELIVER; nonzero size
    L.filter((L["[ShipMode]"] == 1) & (L["[ShipInstruct]"] == 0));
    P.filter(P["[Size]"] >= 1);

    L.deleteColumns({"[ShipMode]", "[ShipInstruct]"});

    stopwatch::timepoint("filter1");

    auto PL = P.inner_join(L, {"[PartKey]"},
                           {
                               {"[Brand]", "[Brand]", copy<B>},
                               {"[Container]", "[Container]", copy<B>},
                               {"[Size]", "[Size]", copy<B>},
                           });

    stopwatch::timepoint("join");

    PL.addColumns({"[OrFilter]", "Revenue", "SumRevenue"});

    // Containers filtered on 4 each, mask down to 2 LSB. Change propagates to
    // original table since we operate on the underlying vector storage.
    auto cntr_mask = ((BSharedVector<T>*)PL["[Container]"].contents.get());
    cntr_mask->mask(0x3);

    // The masked container has two bits, so Container == 0, 1, 2 are ANDs of those bits (or
    // their negations), which go straight into the conjunctions: no equality circuits.
    // Each bit is moved to bit 0, where the predicates below hold their results.
    B cntr_bit0(cntr_mask->size()), cntr_bit1(cntr_mask->size());
    cntr_bit0 = *cntr_mask;
    cntr_bit0.mask(1);
    cntr_bit1.bit_logical_right_shift(*cntr_mask, 1);
    auto not_cntr_bit0 = !cntr_bit0;
    auto not_cntr_bit1 = !cntr_bit1;

    // NOTE: these SIZE checks can be implemented with binary subtraction and
    // LTZ check
    auto b1 = PL["[Brand]"] == BRAND1;
    auto qlo1 = PL["[Quantity]"] >= QUANTITY1;
    auto qhi1 = PL["[Quantity]"] <= QUANTITY1 + 10;
    auto sz1 = PL["[Size]"] <= 5;

    auto b2 = PL["[Brand]"] == BRAND2;
    auto qlo2 = PL["[Quantity]"] >= QUANTITY2;
    auto qhi2 = PL["[Quantity]"] <= QUANTITY2 + 10;
    auto sz2 = PL["[Size]"] <= 10;

    auto b3 = PL["[Brand]"] == BRAND3;
    auto qlo3 = PL["[Quantity]"] >= QUANTITY3;
    auto qhi3 = PL["[Quantity]"] <= QUANTITY3 + 10;
    auto sz3 = PL["[Size]"] <= 15;

    // The comparison operators hand back columns; reach through to the underlying Boolean
    // vector (same idiom as cntr_mask above) so the predicates can be fed to the gate.
    auto vec = [](const std::unique_ptr<orq::relational::EncodedColumn>& c) -> const B* {
        return (const B*)c->contents.get();
    };

    // Container == 0: !bit1 & !bit0;  == 1: !bit1 & bit0;  == 2: bit1 & !bit0.
    auto conj1 = B::multi_and({vec(b1), not_cntr_bit1.get(), not_cntr_bit0.get(), vec(qlo1),
                               vec(qhi1), vec(sz1)});
    auto conj2 = B::multi_and(
        {vec(b2), not_cntr_bit1.get(), &cntr_bit0, vec(qlo2), vec(qhi2), vec(sz2)});
    auto conj3 = B::multi_and(
        {vec(b3), &cntr_bit1, not_cntr_bit0.get(), vec(qlo3), vec(qhi3), vec(sz3)});

    // The three conjunctions need three different brands, so at most one of them holds and their
    // OR is their XOR: local, no AND gates.
    auto or12 = *conj1 ^ *conj2;
    auto orAll = *or12 ^ *conj3;

    *((B*)PL["[OrFilter]"].contents.get()) = *orAll;

    PL.filter(PL["[OrFilter]"]);

    stopwatch::timepoint("filter2");

    PL["Revenue"] = PL["ExtendedPrice"] * (-PL["Discount"] + 100) / 100;

    PL.deleteColumns({"ExtendedPrice", "Discount", "[Brand]", "[Container]", "[Quantity]",
                      "[Size]", "[OrFilter]", "[PartKey]"});

    // sum(valid * Revenue) as one dot product: a single value is exchanged instead of a
    // multiplication on every row followed by a prefix sum.
    PL.convert_b2a_bit(ENC_TABLE_VALID, "SumRevenue");
    auto revenue_sum = ((A*)PL["SumRevenue"].contents.get())
                           ->dot_product(*(A*)PL["Revenue"].contents.get(), PL.size());
    PL.tail(1);
    *((A*)PL["SumRevenue"].contents.get()) = *revenue_sum;

    stopwatch::timepoint("agg");

    stopwatch::done();          // print wall clock time
    stopwatch::profile_done();  // print profiling data

    runTime->print_statistics();
    runTime->print_communicator_statistics();

    ////////////////////////////////////////////////////////////////
    // Correctness Test

#ifndef QUERY_PROFILE
    auto result = PL.open_with_schema(false);

    // sql
    if (pid == 0) {
        print_table(result, pid);
        auto rev = PL.get_column(result, "SumRevenue")[0];

        const char* query = R"sql(
        select
            sum(L.extendedprice * (100 - L.discount) / 100) as revenue
        from
            lineitem as L,
            part as P
        where
            P.partkey = L.partkey
            and L.shipmode = 1 
            and L.shipinstruct = 0
            and ((

                P.brand = ?
                and (P.container & 3) = 0
                and L.quantity >= ? and L.quantity <= ? + 10
                and P.size between 1 and 5
            )
            or
            (
                P.brand = ?
                and (P.container & 3) = 1
                and L.quantity >= ? and L.quantity <= ? + 10
                and P.size between 1 and 10
            )
            or
            (
                P.brand = ?
                and (P.container & 3) = 2
                and L.quantity >= ? and L.quantity <= ? + 10
                and P.size between 1 and 15
            ));
        )sql";

        sqlite3_stmt* stmt;
        auto err = sqlite3_prepare_v2(sqlite_db, query, -1, &stmt, NULL);

        if (err) {
            std::cerr << "sqlite error: " << sqlite3_errmsg(sqlite_db) << "\n";
        }

        sqlite3_bind_int(stmt, 1, BRAND1);
        sqlite3_bind_int(stmt, 2, QUANTITY1);
        sqlite3_bind_int(stmt, 3, QUANTITY1);
        sqlite3_bind_int(stmt, 4, BRAND2);
        sqlite3_bind_int(stmt, 5, QUANTITY2);
        sqlite3_bind_int(stmt, 6, QUANTITY2);
        sqlite3_bind_int(stmt, 7, BRAND3);
        sqlite3_bind_int(stmt, 8, QUANTITY3);
        sqlite3_bind_int(stmt, 9, QUANTITY3);

        sqlite3_step(stmt);
        auto sqlRev = sqlite3_column_int(stmt, 0);

        // std::cout << sqlRev << "\n";
        ASSERT_SAME(sqlRev, rev);
        single_cout("SQL OK");
    }
#endif

    sqlite3_close(sqlite_db);
}