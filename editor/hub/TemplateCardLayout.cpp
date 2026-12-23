// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "hub/TemplateCardLayout.h"

#include "Theme.h"
#include "util/TextFit.h"

#include <algorithm>

using namespace jasperengine;
using namespace jasperengine::editor;

namespace {

    // the picture's size (16:9), in unscaled pixels
    constexpr float kTemplateCardWidth = 240.0f;
    constexpr float kTemplatePictureHeight = 135.0f;

}

hub::TemplateCardGrid hub::layoutTemplateCards(const std::vector<TemplateCardText>& cards, float width) {
    TemplateCardGrid grid;
    const ImGuiStyle& style = ImGui::GetStyle();
    const bool touch = Theme::touchMode();
    const float availableWidth = std::max(Theme::dpi(96.0f), width);
    const float gap = style.ItemSpacing.x;
    int columns = 1;
    float cardWidth = std::min(Theme::dpi(kTemplateCardWidth), availableWidth);
    if (touch) {
        const float minCardWidth = Theme::dpi(150.0f);
        columns = std::clamp((int)((availableWidth + gap) / (minCardWidth + gap)), 1, 3);
        cardWidth = std::max(Theme::dpi(96.0f), (availableWidth - gap * (float)(columns - 1)) / (float)columns);
    }
    const float pictureHeight = cardWidth * (kTemplatePictureHeight / kTemplateCardWidth);
    const ImVec2 padding(Theme::dpi(8.0f), Theme::dpi(6.0f));
    const float lineHeight = ImGui::GetTextLineHeight();
    const float textWidth = cardWidth - 2.0f * padding.x;
    const int descriptionLines = touch ? 3 : MAX_DESCRIPTION_LINES;

    grid.cards.resize(cards.size());
    float rowTop = 0.0f;
    for (size_t rowStart = 0; rowStart < cards.size(); rowStart += (size_t)columns) {
        const size_t rowEnd = std::min(cards.size(), rowStart + (size_t)columns);
        float rowHeight = 0.0f;
        for (size_t i = rowStart; i < rowEnd; i++) {
            TemplateCardRect& card = grid.cards[i];
            bool nameCut = false, descriptionCut = false;
            card.name = textfit::line(cards[i].name, textWidth, &nameCut);
            card.description = textfit::wrapped(cards[i].description, textWidth, descriptionLines, &descriptionCut);
            card.cut = nameCut || descriptionCut;
            card.wrapWidth = textWidth;
            const float descriptionHeight = card.description.empty() ? 0.0f : ImGui::CalcTextSize(card.description.c_str(), nullptr, false, textWidth).y;
            rowHeight = std::max(rowHeight, pictureHeight + padding.y + lineHeight + descriptionHeight + padding.y);
        }
        for (size_t i = rowStart; i < rowEnd; i++) {
            TemplateCardRect& card = grid.cards[i];
            const float x = (float)(i - rowStart) * (cardWidth + gap);
            card.min = ImVec2(x, rowTop);
            card.max = ImVec2(x + cardWidth, rowTop + rowHeight);
            card.pictureBottom = rowTop + pictureHeight;
            card.namePos = ImVec2(x + padding.x, card.pictureBottom + padding.y);
            card.descriptionPos = ImVec2(card.namePos.x, card.namePos.y + lineHeight);
            grid.size.x = std::max(grid.size.x, card.max.x);
        }
        grid.size.y = rowTop + rowHeight;
        rowTop += rowHeight + style.ItemSpacing.y;
    }
    return grid;
}
