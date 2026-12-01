#pragma once

#include <stdexcept>
#include <vector>

#include "core/containers/a_shared_vector.h"
#include "core/containers/b_shared_vector.h"
#include "core/containers/e_vector.h"
#include "encoded_column.h"

namespace orq {
template <typename Share, typename EVector>
class ASharedVector;
template <typename Share, typename EVector>
class BSharedVector;

}  // namespace orq

namespace orq {

}  // namespace orq

namespace orq::relational {
#define DEFINE_COMP_HELPERS(_op_, _name_)                                         \
    template <typename S, typename E>                                             \
    std::unique_ptr<orq::BSharedVector<S, E>> _##_name_##_impl(                   \
        const orq::BSharedVector<S, E>& v1, const orq::BSharedVector<S, E>& v2) { \
        return v1 _op_ v2;                                                        \
    }                                                                             \
    template <typename S, typename E>                                             \
    std::unique_ptr<orq::BSharedVector<S, E>> _##_name_##_impl(                   \
        const orq::ASharedVector<S, E>& v1, const orq::ASharedVector<S, E>& v2) { \
        return _##_name_##_impl(*v1.a2b(), *v2.a2b());                            \
    }                                                                             \
    template <typename S, typename E>                                             \
    std::unique_ptr<orq::BSharedVector<S, E>> _##_name_##_element_impl(           \
        const orq::BSharedVector<S, E>& v1, const int64_t& other) {               \
        orq::Vector<S> v2_(1, (S)other);                                          \
        orq::BSharedVector<S, E> v2 =                                             \
            orq::service::runTime->public_share<E::replicationNumber>(v2_);       \
        return _##_name_##_impl(v1, v2.cyclic_subset_reference(v1.size()));       \
    }                                                                             \
    template <typename S, typename E>                                             \
    std::unique_ptr<orq::BSharedVector<S, E>> _##_name_##_element_impl(           \
        const orq::ASharedVector<S, E>& v1, const int64_t& other) {               \
        return _##_name_##_element_impl(*v1.a2b(), other);                        \
    }


// Define comparison operators (arithmetic inputs are converted with a2b)
DEFINE_COMP_HELPERS(==, eq)
DEFINE_COMP_HELPERS(!=, neq)
DEFINE_COMP_HELPERS(<, lt)
DEFINE_COMP_HELPERS(<=, le)
DEFINE_COMP_HELPERS(>, gt)
DEFINE_COMP_HELPERS(>=, ge)

#undef DEFINE_COMP_HELPERS
}  // namespace orq::relational

namespace orq {
// Comparison operator overloads for ASharedVector and BSharedVector
template <typename S, typename E>
inline auto operator==(const orq::ASharedVector<S, E>& v1, const orq::ASharedVector<S, E>& v2) {
    return orq::relational::_eq_impl(v1, v2);
}

template <typename S, typename E>
inline auto operator!=(const orq::ASharedVector<S, E>& v1, const orq::ASharedVector<S, E>& v2) {
    return orq::relational::_neq_impl(v1, v2);
}

template <typename S, typename E>
inline auto operator==(const orq::ASharedVector<S, E>& v1, const int64_t& other) {
    return orq::relational::_eq_element_impl(v1, other);
}

template <typename S, typename E>
inline auto operator!=(const orq::ASharedVector<S, E>& v1, const int64_t& other) {
    return orq::relational::_neq_element_impl(v1, other);
}

template <typename S, typename E>
inline auto operator<(const orq::ASharedVector<S, E>& v1, const orq::ASharedVector<S, E>& v2) {
    return orq::relational::_lt_impl(v1, v2);
}

template <typename S, typename E>
inline auto operator<=(const orq::ASharedVector<S, E>& v1, const orq::ASharedVector<S, E>& v2) {
    return orq::relational::_le_impl(v1, v2);
}

template <typename S, typename E>
inline auto operator>(const orq::ASharedVector<S, E>& v1, const orq::ASharedVector<S, E>& v2) {
    return orq::relational::_gt_impl(v1, v2);
}

template <typename S, typename E>
inline auto operator>=(const orq::ASharedVector<S, E>& v1, const orq::ASharedVector<S, E>& v2) {
    return orq::relational::_ge_impl(v1, v2);
}

template <typename S, typename E>
inline auto operator<(const orq::ASharedVector<S, E>& v1, const int64_t& other) {
    return orq::relational::_lt_element_impl(v1, other);
}

template <typename S, typename E>
inline auto operator<=(const orq::ASharedVector<S, E>& v1, const int64_t& other) {
    return orq::relational::_le_element_impl(v1, other);
}

template <typename S, typename E>
inline auto operator>(const orq::ASharedVector<S, E>& v1, const int64_t& other) {
    return orq::relational::_gt_element_impl(v1, other);
}

template <typename S, typename E>
inline auto operator>=(const orq::ASharedVector<S, E>& v1, const int64_t& other) {
    return orq::relational::_ge_element_impl(v1, other);
}
}  // namespace orq

namespace orq::relational {

/**
 * A secret-shared column with share and container types.
 *
 * @tparam Share Share data type.
 * @tparam EVector Container data type.
 */
template <typename Share, typename EVector>
class SharedColumn : public EncodedColumn {
    using SVector = SharedVector<Share, EVector>;

    template <typename S, typename C, typename A, typename B, typename V, typename D>
    friend class EncodedTable;

   protected:
    void resize(size_t n) override { static_cast<SVector*>(contents.get())->resize(n); }

    void tail(size_t n) override { static_cast<SVector*>(contents.get())->tail(n); }

    void concatenate(SVector& other) { static_cast<SVector*>(contents.get())->concatenate(other); }

   public:
    static const int replicationNumber = EVector::replicationNumber;

    /**
     * Allocates a shared column with the given encoding and initializes it with zeros.
     * @param _size The column's size in number of elements.
     * @param eType The column's encoding (e.g., A-Shared, B-Shared, etc.).
     */
    explicit SharedColumn(size_t _size, const Encoding& eType) {
        switch (eType) {
            case Encoding::AShared: {
                contents = std::make_unique<ASharedVector<Share, EVector>>(_size);
                break;
            }
            case Encoding::BShared: {
                contents = std::make_unique<BSharedVector<Share, EVector>>(_size);
                break;
            }
        }
        encoding = eType;
    }

    /**
     * Move constructor from an encoded vector.
     * @param _shares The encoded vector whose contents will be moved to the new column.
     * @param col_name new name for the column
     */
    explicit SharedColumn(std::unique_ptr<EncodedVector>&& _shares,
                          const std::string& col_name = "") {
        auto v = _shares.release();
        encoding = v->encoding;
        contents = std::unique_ptr<EncodedVector>(v);
        name = col_name;
    }

    /**
     * Move constructor from an encoded column.
     * @param other The encoded column whose contents will be moved to the new column.
     */
    SharedColumn(std::unique_ptr<EncodedColumn>&& other) {
        auto& v = *other.get();
        encoding = v.encoding;
        contents = v.contents;
    }

    /**
     * Move assignment operator (shallow move) from an encoded column.
     * @param other The encoded column whose contents will be moved to the new column.
     *
     * NOTE: this adopts `other`'s encoding unconditionally -- e.g. dividing two AShared columns
     * (`SharedColumn::operator/`) always produces a BShared result, so assigning it back into a
     * column silently flips that column's actual encoding. By this codebase's convention, a
     * column's name (bracketed = BShared, unbracketed = AShared, see
     * `EncodedTable::isBShared`) is supposed to always match its actual encoding; a mismatch here
     * means some earlier expression produced the "wrong" encoding for the name it's being stored
     * into (most commonly: `X["Unbracketed"] = X["A"] / X["B"]`, a private/private division).
     * Left unchecked, this desync is silent and only surfaces later, as garbage, when other code
     * trusts the name to infer the encoding (e.g. a join's `AggregationSpec` choosing `copy<A>` vs
     * `copy<B>`). Catch it here instead, at the point of the actual mistake.
     */
    SharedColumn& operator=(std::unique_ptr<EncodedColumn>&& other) override {
        auto& c = *other.get();
#ifndef NDEBUG
        if (!name.empty()) {
            bool name_implies_bshared = name.find('[') != std::string::npos;
            bool result_is_bshared = (c.encoding == Encoding::BShared);
            if (name_implies_bshared != result_is_bshared) {
                std::cerr << "ERROR: assigning a " << (result_is_bshared ? "BShared" : "AShared")
                          << " value into column '" << name << "', whose name implies "
                          << (name_implies_bshared ? "BShared" : "AShared")
                          << ". This commonly happens when dividing two private (column) AShared "
                             "values -- the result is always BShared, so the destination must be "
                             "named with brackets to match (or explicitly converted back via "
                             "b2a()/a2b() first).\n";
                abort();
            }
        }
#endif
        this->encoding = c.encoding;
        this->contents.reset(c.contents.release());
        return *this;
    }

    /**
     * @brief Zero out this column
     *
     */
    void zero() override {
        auto v = (SVector*)contents.get();
        v->zero();
    }

    /**
     * @brief
     *
     */
    virtual ~SharedColumn() {};

    /**
     * @return The column's size in number of elements.
     */
    virtual size_t size() const override { return this->contents.get()->size(); }

    /**
     * @return The column's fixed-point precision (from the underlying encoded vector).
     */
    virtual size_t getPrecision() const override { return contents ? contents->getPrecision() : 0; }

    /**
     * @brief Make a deep copy of this column. Deep-copies the underlying vector
     *
     * @return std::unique_ptr<EncodedColumn>
     */
    std::unique_ptr<EncodedColumn> deepcopy() override {
        std::unique_ptr<SharedColumn> s;

        if (encoding == Encoding::AShared) {
            auto v = static_cast<ASharedVector<Share, EVector>*>(contents.get());
            // Create truly independent copies using the new EVector method
            // that ensures each replica has new storage with reset batch state
            EVector copy = v->vector.deepcopy();
            auto new_shared = std::make_unique<ASharedVector<Share, EVector>>(copy);
            s = std::make_unique<SharedColumn>(std::move(new_shared));
        } else {
            auto v = static_cast<BSharedVector<Share, EVector>*>(contents.get());

            EVector copy = v->vector.deepcopy();
            auto new_shared = std::make_unique<BSharedVector<Share, EVector>>(copy);
            s = std::make_unique<SharedColumn>(std::move(new_shared));
        }

        s->encoding = encoding;
        return s;
    }

    /**
     * @brief Elementwise less-than-zero of a BShared column. Will cause an assertion error if
     * called on an AShared column
     *
     * @return std::unique_ptr<EncodedColumn>
     */
    std::unique_ptr<EncodedColumn> ltz() override {
        assert(encoding == Encoding::BShared);
        auto v = static_cast<const BSharedVector<Share, EVector>*>(contents.get());
        return std::make_unique<SharedColumn>(v->ltz());
    }

    // **************************************** //
    //   Either-type operators                  //
    // **************************************** //

    /**
     * @brief Boolean adder or Arithmetic add/subtract
     *
     */
    binary_op_either_type(+);
    binary_op_either_type(-);

    /**
     * @brief Boolean adder or Arithmetic add/subtract with constant
     *
     */
    binary_op_element_either_type(+);
    binary_op_element_either_type(-);

    /**
     * @brief Private division between two columns. The division algorithm only supports BShared
     * inputs, so automatically convert (by calling `a2b`) if any input is AShared. Output will
     * always be BShared.
     *
     * @param other
     * @return std::unique_ptr<EncodedColumn> encoded as a BShared column
     */
    std::unique_ptr<EncodedColumn> operator/(const EncodedColumn& other) const override {
        std::unique_ptr<SharedColumn> s;

        // Temporary unique pointers to hold ownership of converted values
        // Without, pointers will go out of scope once we leave if-block.
        // However, can't use unique for non-converted case because there we
        // do not own the inputs to division.
        std::unique_ptr<BSharedVector<Share, EVector>> t1;
        std::unique_ptr<BSharedVector<Share, EVector>> t2;

        const BSharedVector<Share, EVector>* v1;
        const BSharedVector<Share, EVector>* v2;

        if (encoding == AShared) {
            t1 = static_cast<const ASharedVector<Share, EVector>*>(contents.get())->a2b();
            v1 = t1.get();
        } else {
            v1 = static_cast<const BSharedVector<Share, EVector>*>(contents.get());
        }

        if (other.encoding == AShared) {
            t2 = static_cast<const ASharedVector<Share, EVector>*>(other.contents.get())->a2b();
            v2 = t2.get();
        } else {
            v2 = static_cast<const BSharedVector<Share, EVector>*>(other.contents.get());
        }
        s = std::make_unique<SharedColumn>(*v1 / *v2);
        s->encoding = BShared;
        return s;
    }

    // **************************************** //
    //   Arithmetic operators                   //
    // **************************************** //

    /**
     * @brief Column * Column
     *
     */
    binary_op_downcast(*, AShared, ASharedVector);

    /**
     * @brief Column * Constant
     *
     */
    binary_op_element(*, AShared, ASharedVector);

    /**
     * @brief Unary negation
     *
     */
    unary_op_downcast(-, AShared, ASharedVector);

    /**
     * @brief Public division with constant
     *
     */
    binary_op_fixed_element(/, AShared, ASharedVector);

    /**
     * @brief Binary assignment operators over AShared columns
     *
     */
    binary_assignment_downcast(+=, AShared, ASharedVector);
    binary_assignment_downcast(-=, AShared, ASharedVector);
    binary_assignment_downcast(*=, AShared, ASharedVector);
    binary_assignment_ptr(+=, AShared, ASharedVector);
    binary_assignment_ptr(-=, AShared, ASharedVector);
    binary_assignment_ptr(*=, AShared, ASharedVector);

    // **************************************** //
    //   Boolean operators                      //
    // **************************************** //

    /**
     * @brief Binary operators between BShared columns
     *
     */
    binary_op_downcast(&, BShared, BSharedVector);
    binary_op_downcast(|, BShared, BSharedVector);
    binary_op_downcast(^, BShared, BSharedVector);

    /**
     * @brief Assignment operators between BShared columns
     *
     */
    binary_assignment_downcast(&=, BShared, BSharedVector);
    binary_assignment_downcast(|=, BShared, BSharedVector);
    binary_assignment_downcast(^=, BShared, BSharedVector);
    binary_assignment_ptr(&=, BShared, BSharedVector);
    binary_assignment_ptr(|=, BShared, BSharedVector);
    binary_assignment_ptr(^=, BShared, BSharedVector);

    /**
     * @brief Binary operators with an element
     *
     */
    binary_op_element(&, BShared, BSharedVector);
    binary_op_element(^, BShared, BSharedVector);
    binary_op_element(|, BShared, BSharedVector);

    /**
     * @brief Unary operators on BShared columns
     *
     */
    unary_op_downcast(~, BShared, BSharedVector);
    unary_op_downcast(!, BShared, BSharedVector);

    /**
     * @brief Shift operators on BShared columns
     *
     */
    binary_op_fixed_element(>>, BShared, BSharedVector);
    binary_op_fixed_element(<<, BShared, BSharedVector);

    // **************************************** //
    //   Comparison operators                   //
    // **************************************** //

    /**
     * @brief Comparison operators between two columns
     *
     */
    comparison_op_downcast(==, eq);
    comparison_op_downcast(!=, neq);
    comparison_op_downcast(>, gt);
    comparison_op_downcast(<, lt);
    comparison_op_downcast(>=, ge);
    comparison_op_downcast(<=, le);

    /**
     * @brief Comparison operators between a column and a single element
     *
     */
    comparison_op_element(==, eq);
    comparison_op_element(!=, neq);
    comparison_op_element(<, lt);
    comparison_op_element(<=, le);
    comparison_op_element(>, gt);
    comparison_op_element(>=, ge);
};

/**
 * @brief Operations with pointers
 *
 */
binary_op_ptr_element(+);
binary_op_ptr_element(/);
binary_op_ptr_element(>>);
binary_op_ptr_element(<<);

binary_op_ptr_element(<);
binary_op_ptr_element(<=);
binary_op_ptr_element(>);
binary_op_ptr_element(>=);
binary_op_ptr_element(==);
binary_op_ptr_element(!=);
}  // namespace orq::relational
