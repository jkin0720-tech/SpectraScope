#include "core/RowPyramid.hpp"

namespace ss {

RowPyramid::RowPyramid(int columns, int historyRows, int tileRows, int maxLevels)
    : columns_(columns), tileRows_(tileRows), levels_(maxLevels), historyRows_(historyRows) {
    rowsAt_.resize(size_t(levels_));
    tiles_.resize(size_t(levels_));
    layerBase_.resize(size_t(levels_));
    acc_.resize(size_t(levels_));   // 每层一个累加行（第 0 层直接透传，不用）

    int base = 0;
    for (int L = 0; L < levels_; ++L) {
        // 第 L 层的行数 = ceil(history / 2^L)
        const int factor = 1 << L;
        const int rows = (historyRows_ + factor - 1) / factor;
        const int tiles = std::max(1, (rows + tileRows_ - 1) / tileRows_);
        rowsAt_[size_t(L)] = rows;
        tiles_[size_t(L)] = tiles;
        layerBase_[size_t(L)] = base;
        base += tiles;
    }
    totalTiles_ = base;

    for (int L = 1; L < levels_; ++L) acc_[size_t(L)].assign(size_t(columns_), 0);
}

double RowPyramid::averageEmitsPerRow() const {
    double sum = 0;
    for (int L = 0; L < levels_; ++L) sum += 1.0 / double(1 << L);
    return sum;
}

}  // namespace ss
