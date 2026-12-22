#include "context_menu.h"
#include "i18n.h"
#include <algorithm>
#include <cassert>
#include <format>

using namespace context_menu_constants;

void ContextMenu::BuildItems(const ContextMenuParams& params)
{
    items.clear();

    items.emplace_back(ItemType::NavRow);
    nav_layout.back_enabled = params.can_go_back;
    nav_layout.fwd_enabled = params.can_go_forward;

    items.emplace_back(ItemType::Separator);

    const auto& ls = i18n::S();
    items.emplace_back(ItemType::Text, MenuCommand::NewWindow, params.on_file_entry ? ls.menu_open_in_new_window : ls.menu_new_window);
    items.emplace_back(ItemType::Separator);
    if (params.show_file_items) {
        items.emplace_back(ItemType::Text, MenuCommand::EditFile, ls.menu_edit_file, params.can_edit_file);
        items.emplace_back(ItemType::Text, MenuCommand::Copy, ls.menu_copy, params.has_selection);
        items.emplace_back(ItemType::Text, MenuCommand::CopyFormatted, ls.copy_formatted, params.has_selection);
        items.emplace_back(ItemType::Separator);
    }
    assert(params.zoom);
    zoom = params.zoom;
    on_zoom = params.on_zoom;
    items.emplace_back(ItemType::ZoomRow, MenuCommand::None, ls.menu_zoom);
    items.emplace_back(ItemType::Separator);
    items.emplace_back(ItemType::Text, MenuCommand::ToggleDarkMode, ls.menu_dark_mode, true, params.dark_mode_checked);
    items.emplace_back(ItemType::Separator);
    items.emplace_back(ItemType::Text, MenuCommand::ToggleFilePane, ls.menu_file_pane, true, params.file_pane_checked);
    items.emplace_back(ItemType::Text, MenuCommand::ToggleTocPane, ls.menu_toc_pane, true, params.toc_pane_checked);
}

void ContextMenu::ComputeLayout()
{
    float max_text_w = 0.0f;
    float zoom_row_w = 0.0f;
    for (const auto& item : items) {
        if (item.type == ItemType::ZoomRow) {
            zoom_row_w = PAD_X + Measure(item.text, fmt_text.Get()) + ZOOM_LABEL_GAP + ZOOM_CONTROLS_WIDTH + ZOOM_PAD_RIGHT;
        }
        if (item.type != ItemType::Text) {
            continue;
        }
        max_text_w = std::max(max_text_w, Measure(item.text, fmt_text.Get()));
    }

    const float nav_row_w = CTX_NAV_BUTTONS_WIDTH + 2 * PAD_X;
    const float text_w = CHECK_WIDTH + max_text_w + PAD_X * 2;
    width = std::max({ nav_row_w, text_w, zoom_row_w, MIN_MENU_WIDTH });

    float y = PAD_Y;
    for (auto& item : items) {
        switch (item.type) {
        case ItemType::NavRow: {
            const float row_h = CTX_NAV_BTN_SIZE + 2 * CTX_NAV_ROW_PAD_Y;
            item.rect = { 0, y, width, y + row_h };

            const float cx = width / 2.0f;
            const float bx = cx - CTX_NAV_BUTTONS_WIDTH / 2.0f;
            const float by = y + CTX_NAV_ROW_PAD_Y;
            nav_layout.back_rect = { bx, by, bx + CTX_NAV_BTN_SIZE, by + CTX_NAV_BTN_SIZE };
            nav_layout.fwd_rect = { bx + CTX_NAV_BTN_SIZE + CTX_NAV_BTN_GAP, by, bx + CTX_NAV_BUTTONS_WIDTH, by + CTX_NAV_BTN_SIZE };
            y += row_h;
            break;
        }
        case ItemType::ZoomRow: {
            item.rect = { 0, y, width, y + ITEM_HEIGHT };
            // 右端から 元に戻す・拡大・倍率・縮小 の順に詰める。
            const auto box = [y](float right, float w) { return DipRect{ right - w, y, right, y + ZOOM_BTN_SIZE }; };
            zoom_layout.reset_rect = box(width - ZOOM_PAD_RIGHT, ZOOM_BTN_SIZE);
            zoom_layout.in_rect = box(zoom_layout.reset_rect.left - ZOOM_RESET_GAP, ZOOM_BTN_SIZE);
            zoom_layout.percent_rect = box(zoom_layout.in_rect.left, ZOOM_PERCENT_WIDTH);
            zoom_layout.out_rect = box(zoom_layout.percent_rect.left, ZOOM_BTN_SIZE);
            y += ITEM_HEIGHT;
            break;
        }
        case ItemType::Separator:
            item.rect = { 0, y, width, y + POPUP_SEPARATOR_HEIGHT };
            y += POPUP_SEPARATOR_HEIGHT;
            break;
        case ItemType::Text:
            item.rect = { 0, y, width, y + ITEM_HEIGHT };
            y += ITEM_HEIGHT;
            break;
        default:
            std::unreachable();
        }
    }

    height = y + PAD_Y;
}

std::vector<ContextMenu::Target> ContextMenu::Targets() const
{
    std::vector<Target> targets;
    for (const auto& item : items) {
        switch (item.type) {
        case ItemType::NavRow:
            targets.push_back({ nav_layout.back_rect, MenuCommand::NavBack, nav_layout.back_enabled });
            targets.push_back({ nav_layout.fwd_rect, MenuCommand::NavForward, nav_layout.fwd_enabled });
            break;
        case ItemType::ZoomRow:
            targets.push_back({ zoom_layout.out_rect, MenuCommand::ZoomOut, zoom->CanStep(ZoomDirection::Out) });
            targets.push_back({ zoom_layout.in_rect, MenuCommand::ZoomIn, zoom->CanStep(ZoomDirection::In) });
            targets.push_back({ zoom_layout.reset_rect, MenuCommand::ZoomReset, zoom->CanStep(ZoomDirection::Reset) });
            break;
        case ItemType::Text:
            targets.push_back({ item.rect, item.command, item.enabled });
            break;
        case ItemType::Separator:
            break;
        }
    }
    return targets;
}

MenuCommand ContextMenu::HitTest(float x, float y) const
{
    for (const auto& target : Targets()) {
        if (target.enabled && PointInRect(x, y, target.rect)) {
            return target.command;
        }
    }
    return MenuCommand::None;
}

void ContextMenu::OnPress(UINT msg, float x, float y)
{
    if (msg != WM_MBUTTONDOWN) {
        Run(HitTest(x, y));
    }
}

bool ContextMenu::OnKeyDown(WPARAM key)
{
    const auto targets = Targets();
    const auto count = static_cast<int>(targets.size());
    // hovered から step ずつ、押せるものまで進む。端では反対の端へ回る。
    const auto move = [&](int from, int step) {
        for (int i = 0, at = from; i < count; ++i) {
            at = (at + step + count) % count;
            if (targets[static_cast<size_t>(at)].enabled) {
                hovered = targets[static_cast<size_t>(at)].command;
                return;
            }
        }
    };
    const auto it = std::ranges::find(targets, hovered, &Target::command);
    const int current = it != targets.end() ? static_cast<int>(it - targets.begin()) : -1;
    switch (key) {
    case VK_DOWN:
    case VK_RIGHT:
    case VK_TAB:
        move(current, 1);
        return true;
    case VK_UP:
    case VK_LEFT:
        move(std::max(current, 0), -1);
        return true;
    case VK_HOME:
        move(-1, 1);
        return true;
    case VK_END:
        move(0, -1);
        return true;
    case VK_RETURN:
    case VK_SPACE:
        if (current < 0) {
            return false;
        }
        // 端の倍率に着くと、選んだまま押せなくなる。
        if (it->enabled) {
            Run(hovered);
        }
        return true;
    default:
        return false;
    }
}

void ContextMenu::Run(MenuCommand command)
{
    switch (command) {
    case MenuCommand::None:
        break;
    // ズームは閉じずに倍率だけ変え、続けて押せるようにする。端に着いたボタンは押せなくなる。
    case MenuCommand::ZoomOut:
        on_zoom(ZoomDirection::Out);
        break;
    case MenuCommand::ZoomIn:
        on_zoom(ZoomDirection::In);
        break;
    case MenuCommand::ZoomReset:
        on_zoom(ZoomDirection::Reset);
        break;
    default:
        selected = command;
        done = true;
        break;
    }
}

MenuCommand ContextMenu::Show(HWND owner_hwnd, const ContextMenuParams& params)
{
    ContextMenu s;
    if (!s.Setup(params.env)) {
        return MenuCommand::None;
    }
    s.BuildItems(params);
    s.CreateBaseTextFormats(ICON_FONT_SIZE);
    s.ComputeLayout();
    s.RunModal(owner_hwnd, i18n::S().menu_title, { params.screen_x, params.screen_y });
    return s.selected;
}

void ContextMenu::PaintContent()
{
    for (const auto& item : items) {
        switch (item.type) {
        case ItemType::NavRow:
            DrawNavRow();
            break;
        case ItemType::ZoomRow:
            DrawZoomRow(item);
            break;
        case ItemType::Separator:
            DrawSeparator(item.rect, SEPARATOR_MARGIN_X);
            break;
        case ItemType::Text:
            DrawTextItem(item);
            break;
        default:
            std::unreachable();
        }
    }
}

void ContextMenu::DrawIconButton(const DipRect& rect, const wchar_t* glyph, bool enabled, bool highlighted)
{
    if (highlighted) {
        FillHover(rect);
    }
    DrawLabel(glyph, fmt_icon.Get(), rect, enabled ? brushes.text.Get() : brushes.gray.Get());
}

void ContextMenu::DrawNavRow()
{
    DrawIconButton(nav_layout.back_rect, GLYPH_BACK, nav_layout.back_enabled, hovered == MenuCommand::NavBack);
    DrawIconButton(nav_layout.fwd_rect, GLYPH_FORWARD, nav_layout.fwd_enabled, hovered == MenuCommand::NavForward);
}

void ContextMenu::DrawZoomRow(const Item& item)
{
    DrawLabel(item.text, fmt_text.Get(), { item.rect.left + PAD_X, item.rect.top, zoom_layout.out_rect.left, item.rect.bottom }, brushes.text.Get());

    const auto draw_btn = [&](const DipRect& rect, const wchar_t* glyph, ZoomDirection direction, MenuCommand command) {
        const bool enabled = zoom->CanStep(direction);
        DrawIconButton(rect, glyph, enabled, enabled && hovered == command);
    };
    draw_btn(zoom_layout.out_rect, GLYPH_ZOOM_OUT, ZoomDirection::Out, MenuCommand::ZoomOut);
    draw_btn(zoom_layout.in_rect, GLYPH_ZOOM_IN, ZoomDirection::In, MenuCommand::ZoomIn);
    draw_btn(zoom_layout.reset_rect, GLYPH_ZOOM_RESET, ZoomDirection::Reset, MenuCommand::ZoomReset);

    DrawLabel(std::format(L"{}%", zoom->Percent()), fmt_text_center.Get(), zoom_layout.percent_rect, brushes.text.Get());
}

void ContextMenu::DrawTextItem(const Item& item)
{
    if (item.command == hovered) {
        FillHover({ item.rect.left + HOVER_MARGIN_X, item.rect.top + 1.0f, item.rect.right - HOVER_MARGIN_X, item.rect.bottom - 1.0f });
    }
    if (item.checked) {
        DrawCheck({ item.rect.left + CHECK_LEFT, item.rect.top, item.rect.left + CHECK_WIDTH + 4.0f, item.rect.bottom });
    }
    DrawLabel(item.text, fmt_text.Get(), { item.rect.left + PAD_X, item.rect.top, item.rect.right - TEXT_PAD_RIGHT, item.rect.bottom },
              item.enabled ? brushes.text.Get() : brushes.gray.Get());
}
