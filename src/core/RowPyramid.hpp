// 行金字塔：瀑布历史按时间顺序到来，需要压到「每像素 48 行」这种显示密度。
// 在着色器里逐像素取最大值会被采样次数上限卡住（本机实测 8 次，600 s 视图下
// 只有约 101 s 的可见跨度，短突发整段消失）。这里在 CPU 侧维护一组 2^L 行取
// 最大值的块：第 L 层每 2^L 行合成一块，按块边界增量产出。
//
// 这一层刻意不碰 GL：块合并语义、边界对齐、层布局都能用普通单测覆盖，
// 渲染层只负责把 (level, blockRow, 数据) 上传到对应的纹理层。
#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

namespace ss {

class RowPyramid {
public:
    // columns: 一行多少列（= 瀑布宽度）
    // historyRows: 历史总行数（= 行速率 × 历史秒数）
    // tileRows: 每层纹理瓦片能装多少行（对应 GL 纹理高度）
    // maxLevels: 最多压到 2^(maxLevels-1) 行合一块
    RowPyramid(int columns, int historyRows, int tileRows, int maxLevels = 7);

    int levels() const { return levels_; }
    int columns() const { return columns_; }
    int tileRows() const { return tileRows_; }
    int historyRows() const { return historyRows_; }
    int rowsAtLevel(int level) const { return rowsAt_[size_t(level)]; }
    int tilesAtLevel(int level) const { return tiles_[size_t(level)]; }
    int layerBase(int level) const { return layerBase_[size_t(level)]; }
    int totalTiles() const { return totalTiles_; }
    int mergeFactor(int level) const { return 1 << level; }

    // 第 level 层里，容纳 blockRow 的瓦片序号（环形回绕后）
    int tileIndexOf(int level, int64_t blockRow) const {
        return int((blockRow / tileRows_) % tilesAtLevel(level));
    }
    // 第 level 层里，blockRow 落在瓦片内的行号（行号本身与该层无关，保留参数便于调用对称）
    int rowInTile(int level, int64_t blockRow) const {
        (void)level;
        return int(blockRow % tileRows_);
    }

    // 送入一行（rowIndex 从 0 递增）。把因此「封闭」的块交出去：
    //   sink(level, blockRow, const uint8_t* data)，data 只在回调期间有效。
    // 第 0 层每行都会回调一次；第 L 层每 2^L 行回调一次。
    // 注意：参数名不能叫 emit —— Qt 的 QObject 把 emit 定义成了空宏。
    template <class Sink>
    void push(const uint8_t* row, int64_t rowIndex, Sink&& sink) {
        sink(0, rowIndex, row);
        for (int L = 1; L < levels_; ++L) {
            auto& acc = acc_[size_t(L)];
            for (int c = 0; c < columns_; ++c) {
                if (row[c] > acc[size_t(c)]) acc[size_t(c)] = row[size_t(c)];
            }
            const int64_t mask = (int64_t(1) << L) - 1;
            if ((rowIndex & mask) == mask) {
                sink(L, rowIndex >> L, acc.data());
                std::fill(acc.begin(), acc.end(), uint8_t(0));
            }
        }
    }

    // 稳态下每行平均产出多少块（1 + 1/2 + 1/4 + …），用于估算上传带宽
    double averageEmitsPerRow() const;

private:
    int columns_ = 0;
    int tileRows_ = 0;
    int levels_ = 0;
    int historyRows_ = 0;
    int totalTiles_ = 0;
    std::vector<int> rowsAt_;
    std::vector<int> tiles_;
    std::vector<int> layerBase_;
    std::vector<std::vector<uint8_t>> acc_;
};

}  // namespace ss
