/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "GUIBaseContainer.h"

#include "FileItem.h"
#include "GUIInfoManager.h"
#include "GUILargeTextureManager.h"
#include "GUIListItemLayout.h"
#include "GUIMessage.h"
#include "ServiceBroker.h"
#include "guilib/GUIAudioManager.h"
#include "guilib/GUIComponent.h"
#include "guilib/GUIListItem.h"
#include "guilib/guiinfo/GUIInfoLabels.h"
#include "guilib/listproviders/IListProvider.h"
#include "input/InputManager.h"
#include "input/actions/Action.h"
#include "input/actions/ActionIDs.h"
#include "input/keyboard/KeyIDs.h"
#include "input/mouse/MouseEvent.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "utils/CharsetConverter.h"
#include "utils/MathUtils.h"
#include "utils/SortUtils.h"
#include "utils/StringUtils.h"
#include "utils/TimeUtils.h"
#include "utils/XBMCTinyXML.h"
#include "utils/XMLUtils.h"
#include "utils/log.h"
#include "windowing/GraphicContext.h"
#include "windowing/WinSystem.h"

#include <algorithm>
#include <cmath>
#include <memory>

using namespace KODI;

#define HOLD_TIME_START 100
#define HOLD_TIME_END   3000
#define SCROLLING_GAP   200U
#define SCROLLING_THRESHOLD 300U

CGUIBaseContainer::CGUIBaseContainer(int parentID, int controlID, float posX, float posY, float width, float height, ORIENTATION orientation, const CScroller& scroller, int preloadItems)
    : IGUIContainer(parentID, controlID, posX, posY, width, height)
    , m_scroller(scroller)
{
  m_cursor = 0;
  m_offset = 0;
  m_lastHoldTime = 0;
  m_itemsPerPage = 10;
  m_pageControl = 0;
  m_orientation = orientation;
  m_analogScrollCount = 0;
  m_wasReset = false;
  m_layout = NULL;
  m_focusedLayout = NULL;
  m_cacheItems = preloadItems;
  m_scrollItemsPerFrame = 0.0f;
  m_type = VIEW_TYPE_NONE;
  m_autoScrollMoveTime = 0;
  m_autoScrollDelayTime = 0;
  m_autoScrollIsReversed = false;
  m_lastRenderTime = 0;
}

CGUIBaseContainer::CGUIBaseContainer(const CGUIBaseContainer& other)
  : IGUIContainer(other),
    m_renderOffset(other.m_renderOffset),
    m_analogScrollCount(other.m_analogScrollCount),
    m_lastHoldTime(other.m_lastHoldTime),
    m_orientation(other.m_orientation),
    m_itemsPerPage(other.m_itemsPerPage),
    m_pageControl(other.m_pageControl),
    m_layoutCondition(other.m_layoutCondition),
    m_focusedLayoutCondition(other.m_focusedLayoutCondition),
    m_scroller(other.m_scroller),
    m_listProvider(other.m_listProvider ? other.m_listProvider->Clone() : nullptr),
    m_resetOnRefresh(other.m_resetOnRefresh),
    m_wasReset(other.m_wasReset),
    m_letterOffsets(other.m_letterOffsets),
    m_autoScrollCondition(other.m_autoScrollCondition),
    m_autoScrollMoveTime(other.m_autoScrollMoveTime),
    m_autoScrollDelayTime(other.m_autoScrollDelayTime),
    m_autoScrollIsReversed(other.m_autoScrollIsReversed),
    m_lastRenderTime(other.m_lastRenderTime),
    m_cursor(other.m_cursor),
    m_offset(other.m_offset),
    m_cacheItems(other.m_cacheItems),
    m_scrollTimer(other.m_scrollTimer),
    m_lastScrollStartTimer(other.m_lastScrollStartTimer),
    m_pageChangeTimer(other.m_pageChangeTimer),
    m_clickActions(other.m_clickActions),
    m_focusActions(other.m_focusActions),
    m_unfocusActions(other.m_unfocusActions),
    m_matchTimer(other.m_matchTimer),
    m_match(other.m_match),
    m_scrollItemsPerFrame(other.m_scrollItemsPerFrame),
    m_gestureActive(other.m_gestureActive),
    m_waitForScrollEnd(other.m_waitForScrollEnd),
    m_lastScrollValue(other.m_lastScrollValue)
{
  // Initialize CGUIControl
  m_bInvalidated = true;

  for (const auto& item : other.m_items)
    m_items.emplace_back(std::make_shared<CGUIListItem>(*item));

  for (const auto& layout : other.m_layouts)
    m_layouts.emplace_back(layout, this);

  for (const auto& focusedLayout : other.m_focusedLayouts)
    m_focusedLayouts.emplace_back(focusedLayout, this);
}

CGUIBaseContainer::~CGUIBaseContainer(void)
{
  // release the container from items
  for (const auto& item : m_items)
    item->FreeMemory();
}

void CGUIBaseContainer::DoProcess(unsigned int currentTime, CDirtyRegionList &dirtyregions)
{
  CGUIControl::DoProcess(currentTime, dirtyregions);

  if (m_pageChangeTimer.IsRunning() && m_pageChangeTimer.GetElapsedMilliseconds() > 200)
    m_pageChangeTimer.Stop();
  m_wasReset = false;

  // if not visible, we reset the autoscroll timer
  if (!IsVisible() && m_autoScrollMoveTime)
  {
    ResetAutoScrolling();
  }
}

void CGUIBaseContainer::Process(unsigned int currentTime, CDirtyRegionList &dirtyregions)
{
  // update our auto-scrolling as necessary
  UpdateAutoScrolling(currentTime);

  if (!m_waitForScrollEnd && !m_gestureActive)
    ValidateOffset();

  if (m_bInvalidated)
    UpdateLayout();

  if (!m_layout || !m_focusedLayout) return;

  const float size = m_layout->Size(m_orientation);
  if (!(size > 0))
    return;

  // A scroll requested from rest starts its clock on the next frame: this frame
  // builds the items it reveals, so their build time is not shown as a jump in
  // its first step. Retargets keep the existing scroller update policy.
  // A configured zero duration is represented by one millisecond. Keep its
  // existing clock update rather than adding an otherwise visible frame delay.
  UpdateHoldGlide(currentTime);
  UpdateHoldTick(currentTime);
  UpdateSkinTweens(currentTime);
  // A tick's tween is timed to the ticks: it starts at once.
  const bool startNextFrame = m_scroller.IsScrolling() && !m_wasScrolling &&
                              m_scroller.GetDuration() > 1 && !m_scroller.IsTracking() &&
                              !m_tick.active;
  if (startNextFrame)
    MarkDirtyRegion();
  else
    UpdateScrollOffset(currentTime); // already marks dirty region when scroller is active
  m_wasScrolling = m_scroller.IsScrolling();
  if (m_wasScrolling)
    CServiceBroker::GetGUI()->GetLargeTextureManager().SetScrolling();

  int offset = (int)floorf(m_scroller.GetValue() / size);

  int current;
  float pos, end;
  GetDrawRange(current, pos, end);

  // Free memory not used on screen. While scrolling keep a page more on each
  // side, so a step frees nothing until it comes to rest and a held scroll stays
  // bounded; keep everything when that covers the whole (wrapping) list.
  const int cache = GetCacheCount() / 2;
  const int margin = m_scroller.IsScrolling() ? m_itemsPerPage : 0;
  const int keepFirst = current - margin;
  const int keepLast =
      static_cast<int>(std::floor(std::max(m_scroller.GetValue(), GetOffset() * size) / size)) +
      m_itemsPerPage + 1 + cache + margin;
  if (keepLast - keepFirst <= (int)m_items.size())
    FreeMemory(CorrectOffset(keepFirst, 0), CorrectOffset(keepLast, 0));

  CPoint origin = CPoint(m_posX, m_posY) + m_renderOffset;
  while (pos < end && m_items.size())
  {
    int itemNo = CorrectOffset(current, 0);
    if (itemNo >= (int)m_items.size())
      break;
    bool focused = (current == GetOffset() + GetCursor());
    if (itemNo >= 0)
    {
      std::shared_ptr<CGUIListItem> item = m_items[itemNo];
      item->SetCurrentItem(itemNo + 1);

      // render our item
      if (m_orientation == VERTICAL)
        ProcessItem(origin.x, pos, item, focused, currentTime, dirtyregions);
      else
        ProcessItem(pos, origin.y, item, focused, currentTime, dirtyregions);
    }
    // increment our position
    pos += focused ? m_focusedLayout->Size(m_orientation) : m_layout->Size(m_orientation);
    current++;
  }

  // when we are scrolling up, offset will become lower (integer division, see offset calc)
  // to have same behaviour when scrolling down, we need to set page control to offset+1
  UpdatePageControl(offset + (m_scroller.IsScrollingDown() ? 1 : 0));

  m_lastRenderTime = currentTime;

  CGUIControl::Process(currentTime, dirtyregions);
}

void CGUIBaseContainer::ProcessItem(float posX,
                                    float posY,
                                    std::shared_ptr<CGUIListItem>& item,
                                    bool focused,
                                    unsigned int currentTime,
                                    CDirtyRegionList& dirtyregions)
{
  if (!m_focusedLayout || !m_layout) return;

  // set the origin
  CServiceBroker::GetWinSystem()->GetGfxContext().SetOrigin(posX, posY);

  if (m_bInvalidated)
    item->SetInvalid();
  if (focused)
  {
    if (!item->GetFocusedLayout())
    {
      item->SetFocusedLayout(std::make_unique<CGUIListItemLayout>(*m_focusedLayout, this));
    }
    if (item->GetFocusedLayout())
    {
      if (item != m_lastItem || !HasFocus())
      {
        item->GetFocusedLayout()->SetFocusedItem(0);
      }
      if (item != m_lastItem && HasFocus())
      {
        item->GetFocusedLayout()->ResetAnimation(ANIM_TYPE_UNFOCUS);
        unsigned int subItem = 1;
        if (m_lastItem && m_lastItem->GetFocusedLayout())
          subItem = m_lastItem->GetFocusedLayout()->GetFocusedItem();
        item->GetFocusedLayout()->SetFocusedItem(subItem ? subItem : 1);
      }
      item->GetFocusedLayout()->Process(item.get(), m_parentID, currentTime, dirtyregions);
    }
    m_lastItem = item;
  }
  else
  {
    if (item->GetFocusedLayout())
      item->GetFocusedLayout()->SetFocusedItem(0);  // focus is not set
    if (!item->GetLayout())
    {
      auto layout = std::make_unique<CGUIListItemLayout>(*m_layout, this);
      item->SetLayout(std::move(layout));
    }
    if (item->GetFocusedLayout() && item->GetFocusedLayout()->IsAnimating(ANIM_TYPE_UNFOCUS))
      item->GetFocusedLayout()->Process(item.get(), m_parentID, currentTime, dirtyregions);
    if (item->GetLayout())
      item->GetLayout()->Process(item.get(), m_parentID, currentTime, dirtyregions);
  }

  CServiceBroker::GetWinSystem()->GetGfxContext().RestoreOrigin();
}

void CGUIBaseContainer::BuildRenderItems(std::vector<RENDERITEM>& renderItems) const
{
  renderItems.clear();
  if (!m_layout || !m_focusedLayout)
    return;

  // Re-evaluate current geometry for both depth assignment and rendering. A
  // jump, provider replacement or layout change can precede the next Process().
  int current;
  float pos, end;
  if (!GetDrawRange(current, pos, end))
    return;

  CPoint origin = CPoint(m_posX, m_posY) + m_renderOffset;
  float focusedPos = 0;
  std::shared_ptr<CGUIListItem> focusedItem;

  while (pos < end && m_items.size())
  {
    int itemNo = CorrectOffset(current, 0);
    if (itemNo >= (int)m_items.size())
      break;
    bool focused = (current == GetOffset() + GetCursor());
    if (itemNo >= 0)
    {
      std::shared_ptr<CGUIListItem> item = m_items[itemNo];
      // render our item
      if (focused)
      {
        focusedPos = pos;
        focusedItem = item;
      }
      else
      {
        if (m_orientation == VERTICAL)
          renderItems.emplace_back(RENDERITEM{origin.x, pos, item, false});
        else
          renderItems.emplace_back(RENDERITEM{pos, origin.y, item, false});
      }
    }
    // increment our position
    pos += focused ? m_focusedLayout->Size(m_orientation) : m_layout->Size(m_orientation);
    current++;
  }
  // render focused item last so it can overlap other items
  if (focusedItem)
  {
    if (m_orientation == VERTICAL)
      renderItems.emplace_back(RENDERITEM{origin.x, focusedPos, focusedItem, true});
    else
      renderItems.emplace_back(RENDERITEM{focusedPos, origin.y, focusedItem, true});
  }
}

void CGUIBaseContainer::Render()
{
  if (!m_layout || !m_focusedLayout) return;

  if (CServiceBroker::GetWinSystem()->GetGfxContext().SetClipRegion(m_posX, m_posY, m_width, m_height))
  {
    BuildRenderItems(m_renderItems);

    if (CServiceBroker::GetWinSystem()->GetGfxContext().GetRenderOrder() ==
        RENDER_ORDER_FRONT_TO_BACK)
    {
      for (auto it = std::crbegin(m_renderItems); it != std::crend(m_renderItems); it++)
      {
        RenderItem(it->posX, it->posY, it->item.get(), it->focused);
      }
    }
    else
    {
      for (const auto& renderitem : m_renderItems)
      {
        RenderItem(renderitem.posX, renderitem.posY, renderitem.item.get(), renderitem.focused);
      }
    }

    CServiceBroker::GetWinSystem()->GetGfxContext().RestoreClipRegion();
  }

  CGUIControl::Render();
}


CGUIListItemLayout* CGUIBaseContainer::GetRenderLayout(CGUIListItem* item, bool focused) const
{
  auto* focusedLayout = item->GetFocusedLayout();
  if (focused || (focusedLayout && focusedLayout->IsAnimating(ANIM_TYPE_UNFOCUS)))
    return focusedLayout;
  return item->GetLayout();
}

void CGUIBaseContainer::RenderItem(float posX, float posY, CGUIListItem *item, bool focused)
{
  if (!m_focusedLayout || !m_layout) return;

  // set the origin
  CServiceBroker::GetWinSystem()->GetGfxContext().SetOrigin(posX, posY);

  if (auto* layout = GetRenderLayout(item, focused))
    layout->Render(item, m_parentID);
  CServiceBroker::GetWinSystem()->GetGfxContext().RestoreOrigin();
}

bool CGUIBaseContainer::OnAction(const CAction &action)
{
  EndHoldFor(action);
  if (action.GetID() == KEY_UNICODE)
  {
    std::string letter;
    g_charsetConverter.wToUTF8({action.GetUnicode()}, letter);
    OnJumpLetter(letter);
    return true;
  }
  // stop the timer on any other action
  m_matchTimer.Stop();

  switch (action.GetID())
  {
  case ACTION_MOVE_LEFT:
  case ACTION_MOVE_RIGHT:
  case ACTION_MOVE_DOWN:
  case ACTION_MOVE_UP:
  case ACTION_NAV_BACK:
  case ACTION_PREVIOUS_MENU:
    {
      if (!HasFocus()) return false;

      if (action.GetHoldTime() > HOLD_TIME_START &&
        ((m_orientation == VERTICAL && (action.GetID() == ACTION_MOVE_UP || action.GetID() == ACTION_MOVE_DOWN)) ||
         (m_orientation == HORIZONTAL && (action.GetID() == ACTION_MOVE_LEFT || action.GetID() == ACTION_MOVE_RIGHT))))
      { // action is held down - repeat a number of times
        float speed = std::min(1.0f, (float)(action.GetHoldTime() - HOLD_TIME_START) / (HOLD_TIME_END - HOLD_TIME_START));
        // The 50 ms limit keeps the first hold action (after the remote's repeat delay) from
        // moving a burst of items. Once a glide runs, repeats come at the remote's own rate
        // (CEC up to 500 ms apart): credit the real time between them, so every remote reaches
        // the same speed.
        const HoldScrollSetting hold = GetHoldScrollSetting();
        const bool holding = hold.style == HoldScroll::GLIDE && m_glide.active;
        const unsigned int creditCap = holding ? 600u : 50u;
        unsigned int frameDuration =
            std::min(CTimeUtils::GetFrameTime() - m_lastHoldTime, creditCap);

        // maximal scroll rate is at least 30 items per second, and at most (item_rows/7) items per second
        //  i.e. timed to take 7 seconds to traverse the list at full speed.
        // minimal scroll rate is at least 10 items per second
        float maxSpeed = std::max(frameDuration * 0.001f * 30, frameDuration * 0.001f * GetRows() / 7);
        float minSpeed = frameDuration * 0.001f * 10;
        const float items = std::max(minSpeed, speed * maxSpeed);
        if (hold.style != HoldScroll::OFF)
        {
          const unsigned int now = CTimeUtils::GetFrameTime();
          if (hold.style == HoldScroll::GLIDE)
          {
            // Glide at the speed the user set (10-30 items per second, or the speed of a long
            // list), from the first repeat on or reached over HoldRampSpeed(). The first repeat
            // moves one item, as a press does.
            const unsigned int rampFrom = holding ? m_glide.rampFrom : action.GetHoldTime();
            const float itemsPerSecond =
                hold.ramp ? HoldRampSpeed(action.GetHoldTime(), rampFrom, hold.startPerSecond,
                                          hold.itemsPerSecond, hold.rampMs)
                          : hold.itemsPerSecond;
            const float granted = !holding ? 1.0f : frameDuration * 0.001f * itemsPerSecond;
            const int direction =
                (action.GetID() == ACTION_MOVE_LEFT || action.GetID() == ACTION_MOVE_UP) ? -1
                                                                                         : 1;
            GlideGrant(direction, granted, now, std::min(now - m_lastMoveTime, 150u),
                       action.GetID(),
                       0.001f * (hold.ramp ? hold.startPerSecond : hold.itemsPerSecond));
            m_glide.rampFrom = rampFrom;
          }
          else
            HoldTickRepeat(action, hold, now);
          // Both play the move sound themselves, once each time they move the focus.
          CServiceBroker::GetInputManager().SetActionSoundHandled();
          m_lastHoldTime = now;
          m_lastMoveTime = now;
          return true;
        }
        m_scrollItemsPerFrame += items; // accelerate to max speed
        m_lastHoldTime = CTimeUtils::GetFrameTime();

        if(m_scrollItemsPerFrame < 1.0f)//not enough hold time accumulated for one step
          return true;

        while (m_scrollItemsPerFrame >= 1)
        {
          if (action.GetID() == ACTION_MOVE_LEFT || action.GetID() == ACTION_MOVE_UP)
            MoveUp(false);
          else
            MoveDown(false);
          m_scrollItemsPerFrame--;
        }
        return true;
      }
      else
      {
        //if HOLD_TIME_START is reached we need
        //a sane initial value for calculating m_scrollItemsPerPage
        const unsigned int now = CTimeUtils::GetFrameTime();
        // A press (not a hold) ends a hold and keeps the skin's tween.
        if (m_glide.active)
          EndHoldGlide();
        m_tick = HoldTick();
        m_lastHoldTime = now;
        m_lastMoveTime = now;
        m_scrollItemsPerFrame = 0.0f;
        return CGUIControl::OnAction(action);
      }
    }
  case ACTION_CONTEXT_MENU:
    if (OnContextMenu())
      return true;
    break;
  case ACTION_SHOW_INFO:
    if (m_listProvider)
    {
      const int selected = GetSelectedItem();
      if (selected >= 0 && selected < static_cast<int>(m_items.size()))
      {
        if (m_listProvider->OnInfo(m_items[selected]))
          return true;
      }
    }
    if (OnInfo())
      return true;
    else if (action.GetID())
      return OnClick(action.GetID());

    return false;

  case ACTION_PLAYER_PLAY:
    if (m_listProvider)
    {
      const int selected = GetSelectedItem();
      if (selected >= 0 && selected < static_cast<int>(m_items.size()))
      {
        if (m_listProvider->OnPlay(m_items[selected]))
          return true;
      }
    }
    break;

  case ACTION_FIRST_PAGE:
    SelectItem(0);
    return true;

  case ACTION_LAST_PAGE:
    if (m_items.size())
      SelectItem(m_items.size() - 1);
    return true;

  case ACTION_NEXT_LETTER:
    OnNextLetter();
    return true;
  case ACTION_PREV_LETTER:
    OnPrevLetter();
    return true;
  case ACTION_JUMP_SMS2:
  case ACTION_JUMP_SMS3:
  case ACTION_JUMP_SMS4:
  case ACTION_JUMP_SMS5:
  case ACTION_JUMP_SMS6:
  case ACTION_JUMP_SMS7:
  case ACTION_JUMP_SMS8:
  case ACTION_JUMP_SMS9:
    OnJumpSMS(action.GetID() - ACTION_JUMP_SMS2 + 2);
    return true;

  default:
    break;
  }
  return action.GetID() && OnClick(action.GetID());
}

bool CGUIBaseContainer::OnMessage(CGUIMessage& message)
{
  if (message.GetControlId() == GetID() )
  {
    if (!m_listProvider)
    {
      if (message.GetMessage() == GUI_MSG_LABEL_BIND && message.GetPointer())
      { // bind our items
        Reset();
        CFileItemList *items = static_cast<CFileItemList*>(message.GetPointer());
        for (int i = 0; i < items->Size(); i++)
          m_items.push_back(items->Get(i));
        UpdateLayout(true); // true to refresh all items
        UpdateScrollByLetter();
        SelectItem(message.GetParam1());
        return true;
      }
      else if (message.GetMessage() == GUI_MSG_LABEL_RESET)
      {
        Reset();
        SetPageControlRange();
        return true;
      }
    }
    if (message.GetMessage() == GUI_MSG_ITEM_SELECT)
    {
      SelectItem(message.GetParam1());
      return true;
    }
    else if (message.GetMessage() == GUI_MSG_SETFOCUS)
    {
      if (message.GetParam1()) // subfocus item is specified, so set the offset appropriately
      {
        int offset = GetOffset();
        if (message.GetParam2() && message.GetParam2() == 1)
          offset = 0;
        int item = std::min(offset + message.GetParam1() - 1, (int)m_items.size() - 1);
        SelectItem(item);
      }
    }
    else if (message.GetMessage() == GUI_MSG_ITEM_SELECTED)
    {
      message.SetParam1(GetSelectedItem());
      return true;
    }
    else if (message.GetMessage() == GUI_MSG_PAGE_CHANGE)
    {
      if (message.GetSenderId() == m_pageControl && IsVisible())
      { // update our page if we're visible - not much point otherwise
        if (message.GetParam1() != GetOffset())
          m_pageChangeTimer.StartZero();
        ScrollToOffset(message.GetParam1());
        return true;
      }
    }
    else if (message.GetMessage() == GUI_MSG_REFRESH_LIST)
    { // update our list contents
      for (unsigned int i = 0; i < m_items.size(); ++i)
        m_items[i]->SetInvalid();
    }
    else if (message.GetMessage() == GUI_MSG_REFRESH_THUMBS)
    {
      if (m_listProvider)
        m_listProvider->FreeResources(true);
    }
    else if (message.GetMessage() == GUI_MSG_MOVE_OFFSET)
    {
      int count = message.GetParam1();
      while (count < 0)
      {
        MoveUp(true);
        count++;
      }
      while (count > 0)
      {
        MoveDown(true);
        count--;
      }
      return true;
    }
  }
  return CGUIControl::OnMessage(message);
}

void CGUIBaseContainer::OnUp()
{
  CGUIAction action = GetAction(ACTION_MOVE_UP);
  bool wrapAround = action.GetNavigation() == GetID() || !action.HasActionsMeetingCondition();
  if (m_orientation == VERTICAL && MoveUp(wrapAround))
    return;
  // with horizontal lists it doesn't make much sense to have multiselect labels
  CGUIControl::OnUp();
}

void CGUIBaseContainer::OnDown()
{
  CGUIAction action = GetAction(ACTION_MOVE_DOWN);
  bool wrapAround = action.GetNavigation() == GetID() || !action.HasActionsMeetingCondition();
  if (m_orientation == VERTICAL && MoveDown(wrapAround))
    return;
  // with horizontal lists it doesn't make much sense to have multiselect labels
  CGUIControl::OnDown();
}

void CGUIBaseContainer::OnLeft()
{
  CGUIAction action = GetAction(ACTION_MOVE_LEFT);
  bool wrapAround = action.GetNavigation() == GetID() || !action.HasActionsMeetingCondition();
  if (m_orientation == HORIZONTAL && MoveUp(wrapAround))
    return;
  else if (m_orientation == VERTICAL)
  {
    CGUIListItemLayout *focusedLayout = GetFocusedLayout();
    if (focusedLayout && focusedLayout->MoveLeft())
      return;
  }
  CGUIControl::OnLeft();
}

void CGUIBaseContainer::OnRight()
{
  CGUIAction action = GetAction(ACTION_MOVE_RIGHT);
  bool wrapAround = action.GetNavigation() == GetID() || !action.HasActionsMeetingCondition();
  if (m_orientation == HORIZONTAL && MoveDown(wrapAround))
    return;
  else if (m_orientation == VERTICAL)
  {
    CGUIListItemLayout *focusedLayout = GetFocusedLayout();
    if (focusedLayout && focusedLayout->MoveRight())
      return;
  }
  CGUIControl::OnRight();
}

void CGUIBaseContainer::OnNextLetter()
{
  const int offset = CorrectOffset(GetOffset(), GetCursor());
  // Binary search for first letter offset greater than current position
  auto it = std::upper_bound(m_letterOffsets.begin(), m_letterOffsets.end(), offset,
                             [](int value, const std::pair<int, std::string>& elem)
                             { return value < elem.first; });
  if (it != m_letterOffsets.end())
    SelectItem(it->first);
}

void CGUIBaseContainer::OnPrevLetter()
{
  const int offset = CorrectOffset(GetOffset(), GetCursor());
  if (m_letterOffsets.empty())
    return;
  // Binary search for last letter offset less than current position
  auto it = std::lower_bound(m_letterOffsets.begin(), m_letterOffsets.end(), offset,
                             [](const std::pair<int, std::string>& elem, int value)
                             { return elem.first < value; });
  if (it != m_letterOffsets.begin())
    SelectItem((--it)->first);
}

void CGUIBaseContainer::OnJumpLetter(const std::string& letter, bool skip /*=false*/)
{
  if (m_matchTimer.GetElapsedMilliseconds() < letter_match_timeout)
    m_match += letter;
  else
    m_match = letter;

  m_matchTimer.StartZero();

  // we can't jump through letters if we have none
  if (0 == m_letterOffsets.size())
    return;

  // find the current letter we're focused on
  unsigned int offset = CorrectOffset(GetOffset(), GetCursor());
  unsigned int i      = (offset + ((skip) ? 1 : 0)) % m_items.size();
  do
  {
    std::shared_ptr<CGUIListItem> item = m_items[i];
    std::string label = item->GetLabel();
    if (CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(CSettings::SETTING_FILELISTS_IGNORETHEWHENSORTING))
      label = SortUtils::RemoveArticles(label);
    if (0 == StringUtils::CompareNoCase(label, m_match, m_match.size()))
    {
      SelectItem(i);
      return;
    }
    i = (i+1) % m_items.size();
  } while (i != offset);

  // no match found - repeat with a single letter
  std::wstring wmatch;
  g_charsetConverter.utf8ToW(m_match, wmatch);
  if (wmatch.length() > 1)
  {
    m_match.clear();
    OnJumpLetter(letter, true);
  }
}

void CGUIBaseContainer::OnJumpSMS(int letter)
{
  static const char letterMap[8][6] = { "ABC2", "DEF3", "GHI4", "JKL5", "MNO6", "PQRS7", "TUV8", "WXYZ9" };

  // only 2..9 supported
  if (letter < 2 || letter > 9 || m_letterOffsets.empty())
    return;

  const std::string letters = letterMap[letter - 2];
  // find where we currently are using binary search
  const int offset = CorrectOffset(GetOffset(), GetCursor());
  auto it = std::upper_bound(m_letterOffsets.begin(), m_letterOffsets.end(), offset,
                             [](int value, const std::pair<int, std::string>& elem)
                             { return value < elem.first; });
  // upper_bound gives us the first element > offset, we want the last element <= offset
  if (it != m_letterOffsets.begin())
    --it;

  // now switch to the next letter
  const std::string current = it->second;
  const size_t startPos = (letters.find(current) + 1) % letters.size();
  // now jump to letters[startPos], or another one in the same range if possible
  size_t pos = startPos;
  while (true)
  {
    // check if we can jump to this letter
    for (size_t i = 0; i < m_letterOffsets.size(); i++)
    {
      if (m_letterOffsets[i].second == letters.substr(pos, 1))
      {
        SelectItem(m_letterOffsets[i].first);
        return;
      }
    }
    pos = (pos + 1) % letters.size();
    if (pos == startPos)
      return;
  }
}

bool CGUIBaseContainer::MoveUp(bool wrapAround)
{
  return true;
}

bool CGUIBaseContainer::MoveDown(bool wrapAround)
{
  return true;
}

namespace
{
// Travel a glide keeps in hand beyond the next repeat, so a repeat that is a little late does
// not slow it down
constexpr float GLIDE_MARGIN_MS = 80;
// A glide that stops slows down over at least this long (at most GLIDE_STOP_MAX_MS), so it
// ends on a whole item. From a long list's speed it takes less time, not more than a page.
constexpr float GLIDE_STOP_MS = 180;
constexpr float GLIDE_STOP_MAX_MS = 400;

// Fastest speed, in items per second, at which each tick moves one item. A faster list (one long
// enough) moves more items per tick: more ticks would only cost more, and look no different.
constexpr float HOLD_ONE_ITEM_SPEED = 30;

// Rows from which a list is long for the setting "Faster in long lists". Its label says items:
// that is the same in a list, and its help text says that a line of a wall view counts as one.
// Kodi's own hold path goes past 30 items per second above 210 rows.
constexpr unsigned int HOLD_LONG_LIST_ROWS = 200;

// How long after the last repeat a hold is over without a release (IR remotes report none, and
// many TVs send none after a hold). The list normally stopped before, see HoldLate: until here
// a repeat that was only late carries the hold on at its speed.
float HoldOverdue(float interval)
{
  return std::max(2.5f * interval, 600.0f);
}

// How long after the last repeat a held key no longer moves the list on. Without a release the
// missing repeat is the only sign that the key was let go. Until the second repeat shows how
// often the remote repeats (a CEC adapter repeat rate can be 250 ms), the estimate may be short.
float HoldLate(float interval, float lastGap)
{
  return lastGap == 0 ? std::max(1.3f * interval, 200.0f) : 1.3f * std::max(interval, lastGap);
}
} // namespace

CGUIBaseContainer::HoldScrollSetting CGUIBaseContainer::GetHoldScrollSetting() const
{
  HoldScrollSetting hold;
  const auto settingsComponent = CServiceBroker::GetSettingsComponent();
  if (!settingsComponent || !settingsComponent->GetSettings())
    return hold;
  const auto settings = settingsComponent->GetSettings();
  if (!settings->GetBool(CSettings::SETTING_LOOKANDFEEL_SMOOTHHOLDSCROLL))
    return hold;
  switch (settings->GetInt(CSettings::SETTING_LOOKANDFEEL_HOLDSCROLLSTYLE))
  {
    case 1:
      hold.style = HoldScroll::GLIDE;
      break;
    case 2:
      hold.style = HoldScroll::SKIN;
      break;
    default:
      hold.style = HoldScroll::DEFAULT;
  }
  hold.itemsPerSecond = static_cast<float>(
      std::clamp(settings->GetInt(CSettings::SETTING_LOOKANDFEEL_HOLDSCROLLSPEED), 10, 30));
  hold.ramp = settings->GetInt(CSettings::SETTING_LOOKANDFEEL_HOLDSCROLLMODE) == 0;
  // As the hold path of Kodi: at full speed, 7 seconds for the whole list.
  if (hold.ramp && GetRows() >= HOLD_LONG_LIST_ROWS &&
      settings->GetBool(CSettings::SETTING_LOOKANDFEEL_HOLDSCROLLLONGLISTS))
    hold.itemsPerSecond = std::max(hold.itemsPerSecond, GetRows() / 7.0f);
  hold.rampMs =
      1000 * std::clamp(settings->GetInt(CSettings::SETTING_LOOKANDFEEL_HOLDSCROLLRAMPTIME), 3, 6);
  hold.startPerSecond =
      std::clamp(settings->GetInt(CSettings::SETTING_LOOKANDFEEL_HOLDSCROLLSTARTSPEED), 5, 10);
  return hold;
}

float CGUIBaseContainer::HoldRampSpeed(
    float held, float rampFrom, float start, float top, float rampMs)
{
  // Kodi's ramp, stretched to the ramp-up time set: a straight line from HOLD_TIME_START, and
  // never below the starting speed.
  const float scale = top / (rampMs - HOLD_TIME_START);
  if ((rampFrom - HOLD_TIME_START) * scale <= start)
    return std::clamp((held - HOLD_TIME_START) * scale, start, top);
  // In a long list (or with a remote that repeats late) that line is past the starting speed
  // before the first repeat: speed up from there instead, to be as fast at the same time. A
  // hold that comes late takes half a second.
  const float ramped = (held - rampFrom) / std::max(500.0f, rampMs - rampFrom);
  return std::clamp(start + ramped * (top - start), start, top);
}

void CGUIBaseContainer::HoldTickRepeat(const CAction& action,
                                       const HoldScrollSetting& hold,
                                       unsigned int now)
{
  const int direction =
      (action.GetID() == ACTION_MOVE_LEFT || action.GetID() == ACTION_MOVE_UP) ? -1 : 1;
  if (m_tick.active && m_tick.direction == direction)
  {
    // The repeats only keep the hold going: the ticks set the pace.
    const float gap = std::clamp(static_cast<float>(now - m_tick.lastRepeat), 15.0f, 600.0f);
    m_tick.interval = 0.75f * m_tick.interval + 0.25f * gap;
    m_tick.lastGap = gap;
    m_tick.lastRepeat = now;
    return;
  }
  // The first repeat moves one item at once, as a press does. Then the focus moves one item
  // every whole number of frames nearest the speed set (at 60 Hz: 6 frames for 10 items per
  // second, 3 for 20, 2 for 30). Ramp up starts at the starting speed set and takes the same
  // number of frames off the time between ticks at every tick (rounded to whole frames), so it
  // reaches that speed when the key has been held for the ramp-up time set, as the glide does.
  // From a starting speed below 10 the ticks follow the glide's own speed curve instead: taking
  // the same step off such a long time would leave most of the speed-up to the last few ticks.
  // So do they in a long list, where the speed goes on rising once the ticks are as close as
  // they get.
  const auto winSystem = CServiceBroker::GetWinSystem();
  float fps = winSystem ? winSystem->GetGfxContext().GetFPS() : 60.0f;
  if (!(fps >= 10))
    fps = 60.0f;
  m_tick = HoldTick();
  m_tick.active = true;
  m_tick.wholeTween = hold.style == HoldScroll::SKIN;
  m_tick.direction = direction;
  m_tick.actionId = action.GetID();
  m_tick.frameMs = 1000.0f / fps;
  m_tick.topFrames = std::max(
      1.0f, std::round(fps / std::min(hold.itemsPerSecond, HOLD_ONE_ITEM_SPEED)));
  m_tick.frames = hold.ramp ? std::max(m_tick.topFrames, std::round(fps / hold.startPerSecond))
                            : m_tick.topFrames;
  if (hold.ramp && m_tick.frames > m_tick.topFrames)
  {
    // Ticks n frames apart, n falling by the same step each tick from f0 to f1, take about
    // (f0^2 - f1^2) / (2 * step) frames.
    const float rampFrames =
        std::max(500.0f, static_cast<float>(hold.rampMs) - action.GetHoldTime()) /
        m_tick.frameMs;
    m_tick.rampStep = (m_tick.frames * m_tick.frames - m_tick.topFrames * m_tick.topFrames) /
                      (2 * rampFrames);
    if (hold.startPerSecond < 10 || hold.itemsPerSecond > HOLD_ONE_ITEM_SPEED)
    {
      m_tick.startSpeed = static_cast<float>(hold.startPerSecond);
      m_tick.topSpeed = hold.itemsPerSecond;
      m_tick.rampMs = hold.rampMs;
      m_tick.rampFrom = action.GetHoldTime();
      m_tick.keyDown = now - m_tick.rampFrom;
    }
  }
  m_tick.lastTick = now;
  m_tick.lastRepeat = now;
  m_tick.interval = std::max(30.0f, static_cast<float>(std::min(now - m_lastMoveTime, 150u)));
  m_tick.keyReleases = CServiceBroker::GetInputManager().GetKeyReleaseCount();
  if (m_tick.wholeTween)
  {
    float covered = 0;
    constexpr int SAMPLES = 32;
    for (int i = 0; i < SAMPLES; ++i)
      covered += m_scroller.GetTweenProgress((i + 0.5f) / SAMPLES);
    m_tick.tweenLag = std::max(0.05f, 1 - covered / SAMPLES);
  }
  if (!HoldTickMove(now))
    m_tick = HoldTick();
}

bool CGUIBaseContainer::HoldTickMove(unsigned int now)
{
  int items = 1;
  const bool several = m_tick.itemMs < m_tick.tickMs; // above 30 items per second already
  m_tick.itemMs = 0;
  if (m_tick.startSpeed > 0)
  {
    const float speed = HoldRampSpeed(now - m_tick.keyDown, m_tick.rampFrom, m_tick.startSpeed,
                                      m_tick.topSpeed, m_tick.rampMs);
    m_tick.frames = std::max(m_tick.topFrames, 1000.0f / (m_tick.frameMs * speed));
    if (speed > HOLD_ONE_ITEM_SPEED)
    {
      // The items due since the last tick (at most 100 ms, so a stalled GUI does not jump on, and
      // no burst after a slower tick, whose time was that of one item).
      m_tick.itemMs = 1000.0f / speed;
      m_tick.due += std::min(static_cast<float>(now - m_tick.lastTick),
                             several ? 100.0f : m_tick.topFrames * m_tick.frameMs) /
                    m_tick.itemMs;
      items = std::max(1, static_cast<int>(m_tick.due));
      m_tick.due = std::max(0.0f, m_tick.due - items);
    }
  }
  // Schedule the next tick first, a whole number of frames from this tick's frame (counting
  // from the frame itself, not from when it was due, so the ticks never drift against the
  // frames).
  const float frames = std::max(1.0f, std::round(m_tick.frames));
  m_tick.tickMs = frames * m_tick.frameMs;
  if (m_tick.itemMs == 0)
    m_tick.itemMs = m_tick.tickMs;
  m_tick.lastTick = now;
  if (m_tick.startSpeed == 0)
    m_tick.frames = std::max(m_tick.topFrames, m_tick.frames - m_tick.rampStep);

  m_tickMoves = true;
  int moved = 0;
  while (moved < items && (m_tick.direction > 0 ? MoveDown(false) : MoveUp(false)))
    ++moved;
  m_tickMoves = false;
  if (moved > 0)
    CServiceBroker::GetGUI()->GetAudioManager().PlayActionSound(CAction(m_tick.actionId));
  return moved == items;
}

void CGUIBaseContainer::UpdateHoldTick(unsigned int currentTime)
{
  if (!m_tick.active)
    return;
  // A released key, one whose next repeat is overdue, or a list that lost the focus ends the
  // hold: the list finishes its last tween, and the next move is a press again.
  if (!HasFocus() ||
      CServiceBroker::GetInputManager().GetKeyReleaseCount() != m_tick.keyReleases ||
      currentTime - m_tick.lastRepeat > static_cast<unsigned int>(HoldOverdue(m_tick.interval)))
  {
    m_tick = HoldTick();
    return;
  }
  // No tick while the next repeat is late: the key was probably let go.
  if (currentTime - m_tick.lastRepeat >
      static_cast<unsigned int>(HoldLate(m_tick.interval, m_tick.lastGap)))
  {
    CServiceBroker::GetInputManager().EndKeyHold();
    return;
  }
  // A tick is due on the frame nearest its time (frame times are counted as differences: as a
  // float, a frame time after days of uptime is too coarse for a tick interval).
  if (static_cast<float>(currentTime - m_tick.lastTick) + m_tick.frameMs / 2 < m_tick.tickMs)
    return;
  if (!HoldTickMove(currentTime))
    m_tick = HoldTick();
}

void CGUIBaseContainer::UpdateSkinTweens(unsigned int currentTime)
{
  if (m_skinTweens.parts.empty())
    return;
  // Something else took the scroller over (a press, a page jump): the list goes on from there.
  if (!m_scroller.IsTracking())
  {
    m_skinTweens = SkinTweens();
    return;
  }
  float left = 0;
  auto& parts = m_skinTweens.parts;
  for (auto part = parts.begin(); part != parts.end();)
  {
    const float elapsed = static_cast<float>(currentTime - part->start);
    if (elapsed >= part->duration)
    {
      part = parts.erase(part);
      continue;
    }
    left += part->step * (1 - m_scroller.GetTweenProgress(elapsed / part->duration));
    ++part;
  }
  m_scroller.SetTrackValue(m_skinTweens.target - left);
  if (parts.empty())
  {
    m_scroller.EndTrack();
    m_skinTweens = SkinTweens();
  }
}

void CGUIBaseContainer::GlideGrant(int direction,
                                   float items,
                                   unsigned int now,
                                   unsigned int firstInterval,
                                   int actionId,
                                   float minSpeed)
{
  if (!m_glide.active || m_glide.direction != direction)
  {
    m_glide = HoldGlide();
    m_glide.active = true;
    m_glide.direction = direction;
    m_glide.interval = std::max(30.0f, static_cast<float>(firstInterval));
    m_glide.rate = items / m_glide.interval;
    m_glide.lastUpdate = now;
    m_glide.keyReleases = CServiceBroker::GetInputManager().GetKeyReleaseCount();
    // A tap's tween still running in this direction: the glide starts where the list is and
    // travels the rest of that tween first, so a quick second press neither jumps nor snaps.
    if (m_layout && m_scroller.IsScrolling() && !m_scroller.IsTracking())
    {
      const float size = m_layout->Size(m_orientation);
      const float target = m_scroller.GetTarget();
      const float left = (target - m_scroller.GetValue()) * direction / size;
      if (left > 0.01f)
      {
        m_scroller.TrackTo(target);
        m_glide.tracking = true;
        m_glide.trackTarget = target;
        m_glide.trackStep = 0;
        m_glide.position = -left;
      }
    }
  }
  else
  {
    const float gap =
        std::clamp(static_cast<float>(now - m_glide.lastGrant), 15.0f, 600.0f);
    m_glide.interval = 0.75f * m_glide.interval + 0.25f * gap;
    m_glide.lastGap = gap;
    m_glide.rate = 0.75f * m_glide.rate + 0.25f * items / gap;
  }
  m_glide.lastGrant = now;
  // A repeat after all (it was only late): glide on from where the slow-down has got to.
  m_glide.stopping = false;
  m_glide.released = false;
  m_glide.actionId = actionId;
  m_glide.goal += items;
  // Travel at the rate the repeats grant items. Keep about 1.1 intervals of travel in hand
  // so a repeat that comes a little late does not stop the glide; a larger or smaller
  // backlog changes the speed gently, over 4 intervals.
  const float backlog = m_glide.goal - m_glide.position;
  // ... plus a margin, so a repeat that is only a little late does not slow the glide down.
  const float wanted = m_glide.rate * (1.1f * m_glide.interval + GLIDE_MARGIN_MS);
  // ... and never below the speed a hold starts with (minSpeed, items per ms).
  m_glide.speed = std::max({minSpeed, 0.5f * m_glide.rate,
                            m_glide.rate + (backlog - wanted) / (4 * m_glide.interval)});
  MarkDirtyRegion();
}

void CGUIBaseContainer::UpdateHoldGlide(unsigned int currentTime)
{
  if (!m_glide.active)
  {
    // A glide that ended without EndHoldGlide (Reset) must not leave the scroller following
    // a glide that no longer moves it (the Skin tweens move it themselves).
    if (m_scroller.IsTracking() && m_skinTweens.parts.empty())
      m_scroller.EndTrack();
    return;
  }
  // A list that lost the focus to another control stops at once, as the ticks do.
  if (!HasFocus())
  {
    EndHoldGlide();
    return;
  }
  // The key was let go, its next repeat is overdue, or late (many TVs send no release after a
  // hold): slow down to a stop on a whole item. A late repeat that comes after all glides on.
  const unsigned int sinceGrant = currentTime - m_glide.lastGrant;
  const bool overdue = sinceGrant > static_cast<unsigned int>(HoldOverdue(m_glide.interval));
  if (!m_glide.released &&
      (CServiceBroker::GetInputManager().GetKeyReleaseCount() != m_glide.keyReleases || overdue))
  {
    if (overdue)
      CLog::Log(LOGDEBUG, "CGUIBaseContainer::{} - control {}: no repeat for {} ms", __FUNCTION__,
                GetID(), sinceGrant);
    else
      CLog::Log(LOGDEBUG, "CGUIBaseContainer::{} - control {}: key released", __FUNCTION__,
                GetID());
    m_glide.released = true;
    CServiceBroker::GetInputManager().EndKeyHold();
    if (!m_glide.stopping)
      BeginGlideStop();
  }
  else if (!m_glide.stopping &&
           sinceGrant > static_cast<unsigned int>(HoldLate(m_glide.interval, m_glide.lastGap)))
  {
    CServiceBroker::GetInputManager().EndKeyHold();
    BeginGlideStop();
  }
  const unsigned int dt = currentTime - m_glide.lastUpdate;
  m_glide.lastUpdate = currentTime;
  const float previous = m_glide.position;
  if (m_glide.stopping)
  {
    // The speed falls to 0 along a smoothstep: it eases off first, then settles onto the item.
    const float u =
        m_glide.stopTime > 0
            ? std::min(1.0f, static_cast<float>(currentTime - m_glide.stopStart) / m_glide.stopTime)
            : 1.0f;
    m_glide.position = m_glide.stopFrom +
                       (m_glide.stopAt - m_glide.stopFrom) * u * (2 - 2 * u * u + u * u * u);
    // Exactly there at the end: rounded just short of it, the glide would never be over.
    if (u >= 1)
      m_glide.position = m_glide.stopAt;
  }
  else
    m_glide.position += m_glide.speed * dt;
  if (dt > 0)
    m_glide.moving = (m_glide.position - previous) / dt;
  // Move the focus as soon as the glide enters an item: the scroller then reaches that item
  // at the glide speed when the glide reaches it.
  const int want = static_cast<int>(std::ceil(m_glide.position - 0.0001f));
  bool moved = true;
  const int steps = m_glide.steps;
  while (moved && m_glide.steps < want)
  {
    m_glideMoves = true;
    moved = m_glide.direction > 0 ? MoveDown(false) : MoveUp(false);
    m_glideMoves = false;
    if (moved)
      m_glide.steps++;
  }
  // One sound, also for the several items per frame of a long list.
  if (m_glide.steps > steps)
    CServiceBroker::GetGUI()->GetAudioManager().PlayActionSound(CAction(m_glide.actionId));
  if (!moved)
  {
    EndHoldGlide();
    return;
  }
  if (m_glide.tracking && m_scroller.IsTracking() && m_layout)
  {
    // The last offset step started at glide position trackStep - 1 and ends at trackStep.
    const float size = m_layout->Size(m_orientation);
    const float maxLeft = m_glide.trackStep == 0 ? 1e6f : 1.0f;
    const float left = std::min(maxLeft, std::max(0.0f, m_glide.trackStep - m_glide.position));
    float value = m_glide.trackTarget - m_glide.direction * left * size;
    // never move backwards (e.g. while a tap's tween was still ahead)
    if ((value - m_scroller.GetValue()) * m_glide.direction < 0)
      value = m_scroller.GetValue();
    m_scroller.SetTrackValue(value);
  }
  // Once stopped on its item, a glide whose key was let go is over.
  if (m_glide.stopping && m_glide.released && m_glide.position >= m_glide.stopAt)
  {
    EndHoldGlide();
    return;
  }
  MarkDirtyRegion();
}

void CGUIBaseContainer::BeginGlideStop()
{
  // Stop on the first whole item at least GLIDE_STOP_MS away at half the speed (the distance
  // a smoothstep slow-down covers), starting from the previous frame so no frame stands still.
  const float speed = std::max(0.0f, m_glide.moving);
  m_glide.stopping = true;
  m_glide.stopStart = m_glide.lastUpdate;
  m_glide.stopFrom = m_glide.position;
  const float travel =
      std::min(speed * GLIDE_STOP_MS / 2, std::max(3.0f, static_cast<float>(m_itemsPerPage)));
  m_glide.stopAt = std::ceil(m_glide.position + travel - 0.0001f);
  const float distance = m_glide.stopAt - m_glide.position;
  m_glide.stopTime = distance > 0.0001f
                         ? std::min(2 * distance / std::max(speed, 0.0001f), GLIDE_STOP_MAX_MS)
                         : 0;
}

void CGUIBaseContainer::EndHoldGlide()
{
  if (!m_glide.active)
    return;
  // Granted items not reached yet are dropped: the focus is on the item the glide is in.
  const HoldGlide glide = m_glide;
  m_glide = HoldGlide();
  if (!m_scroller.IsTracking() || !m_layout)
    return;
  const float size = m_layout->Size(m_orientation);
  m_scroller.SettleTo(GetOffset() * size, std::max(0.0f, glide.moving) * size,
                      CTimeUtils::GetFrameTime());
}

void CGUIBaseContainer::EndHoldFor(const CAction& action)
{
  switch (action.GetID())
  {
    case ACTION_MOVE_LEFT:
    case ACTION_MOVE_RIGHT:
    case ACTION_MOVE_UP:
    case ACTION_MOVE_DOWN:
      return;
    default:
      EndHoldGlide();
      m_tick = HoldTick();
  }
}

// scrolls the said amount
void CGUIBaseContainer::Scroll(int amount)
{
  ResetAutoScrolling();
  ScrollToOffset(GetOffset() + amount);
}

std::pair<int, int> CGUIBaseContainer::GetVisibleItemRange() const
{
  int row;
  float pos, end;
  if (!m_layout || !m_focusedLayout || !GetDrawRange(row, pos, end))
    return {0, 0};

  // The items Process() lays out, preloaded ones included. All of them are rendered, clipped
  // only to the container, and an item layout can draw outside its slot, so a preloaded
  // neighbour may be partly on screen.
  const int focus = GetOffset() + GetCursor();
  const int first = row;
  while (pos < end)
  {
    pos += row == focus ? m_focusedLayout->Size(m_orientation) : m_layout->Size(m_orientation);
    ++row;
  }
  return {CorrectOffset(first, 0), row - first};
}

int CGUIBaseContainer::GetSelectedItem() const
{
  return CorrectOffset(GetOffset(), GetCursor());
}

std::shared_ptr<CGUIListItem> CGUIBaseContainer::GetListItem(int offset, unsigned int flag) const
{
  if (!m_items.size() || !m_layout)
    return std::shared_ptr<CGUIListItem>();
  int item = GetSelectedItem() + offset;
  if (flag & INFOFLAG_LISTITEM_POSITION) // use offset from the first item displayed, taking into account scrolling
    item = CorrectOffset((int)(m_scroller.GetValue() / m_layout->Size(m_orientation)), offset);

  if (flag & INFOFLAG_LISTITEM_ABSOLUTE) // use offset from the first item
    item = CorrectOffset(0, offset);

  if (flag & INFOFLAG_LISTITEM_WRAP)
  {
    item %= ((int)m_items.size());
    if (item < 0) item += m_items.size();
    return m_items[item];
  }
  else
  {
    if (item >= 0 && item < (int)m_items.size())
      return m_items[item];
  }
  return std::shared_ptr<CGUIListItem>();
}

CGUIListItemLayout *CGUIBaseContainer::GetFocusedLayout() const
{
  std::shared_ptr<CGUIListItem> item = GetListItem(0);
  if (item.get()) return item->GetFocusedLayout();
  return NULL;
}

bool CGUIBaseContainer::OnMouseOver(const CPoint &point)
{
  // select the item under the pointer
  if (!m_waitForScrollEnd)
    SelectItemFromPoint(point - CPoint(m_posX, m_posY));
  return CGUIControl::OnMouseOver(point);
}

EVENT_RESULT CGUIBaseContainer::OnMouseEvent(const CPoint& point, const MOUSE::CMouseEvent& event)
{
  if (event.m_id == ACTION_MOUSE_LEFT_CLICK ||
      event.m_id == ACTION_MOUSE_DOUBLE_CLICK ||
      event.m_id == ACTION_MOUSE_RIGHT_CLICK)
  {
    // Cancel touch
    m_waitForScrollEnd = false;
    int select = GetSelectedItem();
    if (SelectItemFromPoint(point - CPoint(m_posX, m_posY)))
    {
      if (event.m_id != ACTION_MOUSE_RIGHT_CLICK || select == GetSelectedItem())
        OnClick(event.m_id);
      return EVENT_RESULT_HANDLED;
    }
  }
  else if (event.m_id == ACTION_MOUSE_WHEEL_UP)
  {
    Scroll(-1);
    return EVENT_RESULT_HANDLED;
  }
  else if (event.m_id == ACTION_MOUSE_WHEEL_DOWN)
  {
    Scroll(1);
    return EVENT_RESULT_HANDLED;
  }
  else if (event.m_id == ACTION_GESTURE_NOTIFY)
  {
    m_waitForScrollEnd = true;
    m_lastScrollValue = m_scroller.GetValue();
    return (m_orientation == HORIZONTAL) ? EVENT_RESULT_PAN_HORIZONTAL : EVENT_RESULT_PAN_VERTICAL;
  }
  else if (event.m_id == ACTION_GESTURE_BEGIN)
  { // grab exclusive access
    m_gestureActive = true;
    CGUIMessage msg(GUI_MSG_EXCLUSIVE_MOUSE, GetID(), GetParentID());
    SendWindowMessage(msg);
    return EVENT_RESULT_HANDLED;
  }
  else if (event.m_id == ACTION_GESTURE_PAN)
  { // do the drag and validate our offset (corrects for end of scroll)
    m_scroller.SetValue(m_scroller.GetValue() - ((m_orientation == HORIZONTAL) ? event.m_offsetX : event.m_offsetY));
    float size = (m_layout) ? m_layout->Size(m_orientation) : 10.0f;
    int offset = MathUtils::round_int(static_cast<double>(m_scroller.GetValue() / size));
    m_lastScrollStartTimer.Stop();
    m_scrollTimer.Start();
    const int absCursor = CorrectOffset(GetOffset(), GetCursor());
    SetOffset(offset);
    ValidateOffset();
    // Notify Application if Inertial scrolling reaches lists end
    if (m_waitForScrollEnd)
    {
      if (fabs(m_scroller.GetValue() - m_lastScrollValue) < 0.001f)
      {
        m_waitForScrollEnd = false;
        return EVENT_RESULT_UNHANDLED;
      }
      else
        m_lastScrollValue = m_scroller.GetValue();
    }
    else
    {
      CGUIBaseContainer::SetCursor(absCursor - CorrectOffset(GetOffset(), 0));
    }
    return EVENT_RESULT_HANDLED;
  }
  else if (event.m_id == ACTION_GESTURE_END || event.m_id == ACTION_GESTURE_ABORT)
  { // release exclusive access
    CGUIMessage msg(GUI_MSG_EXCLUSIVE_MOUSE, 0, GetParentID());
    SendWindowMessage(msg);
    m_scrollTimer.Stop();
    // and compute the nearest offset from this and scroll there
    float size = (m_layout) ? m_layout->Size(m_orientation) : 10.0f;
    float offset = m_scroller.GetValue() / size;
    int toOffset = MathUtils::round_int(static_cast<double>(offset));
    if (toOffset < offset)
      SetOffset(toOffset+1);
    else
      SetOffset(toOffset-1);
    ScrollToOffset(toOffset);
    ValidateOffset();
    SetCursor(GetCursor());
    SetFocus(true);
    m_waitForScrollEnd = false;
    m_gestureActive = false;
    return EVENT_RESULT_HANDLED;
  }
  return EVENT_RESULT_UNHANDLED;
}

bool CGUIBaseContainer::OnClick(int actionID)
{
  int subItem = 0;
  if (actionID == ACTION_SELECT_ITEM || actionID == ACTION_MOUSE_LEFT_CLICK)
  {
    if (m_listProvider)
    { // "select" action
      int selected = GetSelectedItem();
      if (selected >= 0 && selected < static_cast<int>(m_items.size()))
      {
        // One of the actions could trigger a reload of the GUI which destroys
        // this CGUIBaseContainer and therefore the m_items[selected] we are
        // going to process. The shared_ptr ensures that item survives until
        // it has been processed.
        std::shared_ptr<CGUIListItem> item = m_items[selected];

        if (m_clickActions.HasActionsMeetingCondition())
          m_clickActions.ExecuteActions(0, GetParentID(), item);
        else
          m_listProvider->OnClick(item);
      }
      return true;
    }
    // grab the currently focused subitem (if applicable)
    CGUIListItemLayout *focusedLayout = GetFocusedLayout();
    if (focusedLayout)
      subItem = focusedLayout->GetFocusedItem();
  }
  else if (actionID == ACTION_MOUSE_RIGHT_CLICK)
  {
    if (OnContextMenu())
      return true;
  }
  // Don't know what to do, so send to our parent window.
  CGUIMessage msg(GUI_MSG_CLICKED, GetID(), GetParentID(), actionID, subItem);
  return SendWindowMessage(msg);
}

bool CGUIBaseContainer::OnContextMenu()
{
  if (m_listProvider)
  {
    int selected = GetSelectedItem();
    if (selected >= 0 && selected < static_cast<int>(m_items.size()))
    {
      m_listProvider->OnContextMenu(m_items[selected]);
      return true;
    }
  }
  return false;
}

std::string CGUIBaseContainer::GetDescription() const
{
  std::string strLabel;
  int item = GetSelectedItem();
  if (item >= 0 && item < (int)m_items.size())
  {
    std::shared_ptr<CGUIListItem> pItem = m_items[item];
    if (pItem->m_bIsFolder)
      strLabel = StringUtils::Format("[{}]", pItem->GetLabel());
    else
      strLabel = pItem->GetLabel();
  }
  return strLabel;
}

void CGUIBaseContainer::SetFocus(bool bOnOff)
{
  if (bOnOff != HasFocus())
  {
    SetInvalid();
    m_lastItem.reset();
  }
  CGUIControl::SetFocus(bOnOff);
}

void CGUIBaseContainer::SaveStates(std::vector<CControlState> &states)
{
  if (!m_listProvider || !m_listProvider->AlwaysFocusDefaultItem())
    states.emplace_back(GetID(), GetSelectedItem());
}

void CGUIBaseContainer::SetPageControl(int id)
{
  m_pageControl = id;
}

bool CGUIBaseContainer::GetOffsetRange(int &minOffset, int &maxOffset) const
{
  minOffset = 0;
  maxOffset = GetRows() - m_itemsPerPage;
  return true;
}

void CGUIBaseContainer::ValidateOffset()
{
}

void CGUIBaseContainer::AllocResources()
{
  CGUIControl::AllocResources();
  CalculateLayout();
  if (m_listProvider)
  {
    UpdateListProvider(true);
  }
}

void CGUIBaseContainer::FreeResources(bool immediately)
{
  CGUIControl::FreeResources(immediately);
  if (m_listProvider)
  {
    if (immediately)
    {
      Reset();
      m_listProvider->Reset();
    }
  }
  // A hold does not outlive its window: shown again, the list would move on by itself.
  m_glide = HoldGlide();
  m_tick = HoldTick();
  m_skinTweens = SkinTweens();
  m_scroller.Stop();
}

void CGUIBaseContainer::UpdateLayout(bool updateAllItems)
{
  if (updateAllItems)
  { // free memory of items
    for (iItems it = m_items.begin(); it != m_items.end(); ++it)
      (*it)->FreeMemory();
  }
  // and recalculate the layout
  CalculateLayout();
  SetPageControlRange();
  MarkDirtyRegion();
}

void CGUIBaseContainer::SetPageControlRange()
{
  if (m_pageControl)
  {
    CGUIMessage msg(GUI_MSG_LABEL_RESET, GetID(), m_pageControl, m_itemsPerPage, GetRows());
    SendWindowMessage(msg);
    m_lastPageControlOffset.reset(); // invalidate cache when range changes
  }
}

void CGUIBaseContainer::UpdatePageControl(int offset)
{
  if (m_pageControl && m_lastPageControlOffset != offset)
  {
    CGUIMessage msg(GUI_MSG_ITEM_SELECT, GetID(), m_pageControl, offset);
    SendWindowMessage(msg);
    m_lastPageControlOffset = offset;
  }
}

void CGUIBaseContainer::UpdateVisibility(const CGUIListItem *item)
{
  CGUIControl::UpdateVisibility(item);

  if (!IsVisible() && !CGUIControl::CanFocus())
    return; // no need to update the content if we're not visible and we can't focus

  // update layouts in case of condition changed
  if ((m_layout && m_layout->CheckCondition() != m_layoutCondition) ||
      (m_focusedLayout && m_focusedLayout->CheckCondition() != m_focusedLayoutCondition))
  {
    if (m_layout)
      m_layoutCondition = m_layout->CheckCondition();
    if (m_focusedLayout)
      m_focusedLayoutCondition = m_focusedLayout->CheckCondition();

    int itemIndex = GetSelectedItem();
    UpdateLayout(true); // true to refresh all items
    SelectItem(itemIndex);
  }

  UpdateListProvider();
}

void CGUIBaseContainer::AssignDepth()
{
  // Use the current draw enumeration, including panel/wrapping focus mapping.
  // The previous Render() list can be stale after scrolling or replacing items.
  std::vector<RENDERITEM> renderItems;
  renderItems.swap(m_depthItems);
  BuildRenderItems(renderItems);
  for (const auto& renderItem : renderItems)
  {
    if (auto* layout = GetRenderLayout(renderItem.item.get(), renderItem.focused))
      layout->AssignDepth();
  }
  // Retain capacity without retaining item owners across processing stages.
  // If depth assignment throws, the local vector still releases its owners.
  renderItems.clear();
  m_depthItems.swap(renderItems);
}

void CGUIBaseContainer::UpdateListProvider(bool forceRefresh /* = false */)
{
  if (m_listProvider)
  {
    if (m_listProvider->Update(forceRefresh))
    {
      // save the current item
      int currentItem = GetSelectedItem();
      CGUIListItem *current = (currentItem >= 0 && currentItem < (int)m_items.size()) ? m_items[currentItem].get() : NULL;
      const std::string prevSelectedPath((current && current->IsFileItem()) ? static_cast<CFileItem *>(current)->GetPath() : "");

      Reset();
      m_listProvider->Fetch(m_items);
      SetPageControlRange();
      if (m_resetOnRefresh && !HasFocus())
      {
        // The skin wants new content shown from the first item while the container is not
        // focused. After Reset() this selection jumps instead of scrolling.
        SelectItem(0);
      }
      else
      {
        // update the newly selected item
        bool found = false;

        // first, try to re-identify selected item by comparing item pointers, though it is not guaranteed that item instances got not recreated on update.
        for (int i = 0; i < (int)m_items.size(); i++)
        {
          if (m_items[i].get() == current)
          {
            found = true;
            if (i != currentItem)
            {
              SelectItem(i);
              break;
            }
          }
        }
        if (!found && !prevSelectedPath.empty())
        {
          // as fallback, try to re-identify selected item by comparing item paths.
          for (int i = 0; i < static_cast<int>(m_items.size()); i++)
          {
            const std::shared_ptr<CGUIListItem> c(m_items[i]);
            if (c->IsFileItem())
            {
              const std::string &selectedPath = static_cast<CFileItem *>(c.get())->GetPath();
              if (selectedPath == prevSelectedPath)
              {
                found = true;
                if (i != currentItem)
                {
                  SelectItem(i);
                  break;
                }
              }
            }
          }
        }
        if (!found && currentItem >= (int)m_items.size())
          SelectItem(m_items.size()-1);
      }
      SetInvalid();
    }
    // always update the scroll by letter, as the list provider may have altered labels
    // while not actually changing the list items.
    UpdateScrollByLetter();
  }
}

void CGUIBaseContainer::CalculateLayout()
{
  CGUIListItemLayout *oldFocusedLayout = m_focusedLayout;
  CGUIListItemLayout *oldLayout = m_layout;
  GetCurrentLayouts();

  // calculate the number of items to display
  if (!m_focusedLayout || !m_layout)
    return;

  if (oldLayout == m_layout && oldFocusedLayout == m_focusedLayout)
    return; // nothing has changed, so don't update stuff

  m_itemsPerPage = std::max((int)((Size() - m_focusedLayout->Size(m_orientation)) / m_layout->Size(m_orientation)) + 1, 1);

  // Pre-allocate render items vector to avoid per-frame allocations
  m_renderItems.reserve(m_itemsPerPage + m_cacheItems * 2 + 1);

  // ensure that the scroll offset is a multiple of our size
  m_scroller.SetValue(GetOffset() * m_layout->Size(m_orientation));
}

void CGUIBaseContainer::UpdateScrollByLetter()
{
  m_letterOffsets.clear();
  m_letterOffsets.reserve(30); // Pre-allocate for typical alphabet size

  // for scrolling by letter we have an offset table into our vector.
  std::string currentMatch;
  for (unsigned int i = 0; i < m_items.size(); i++)
  {
    std::shared_ptr<CGUIListItem> item = m_items[i];
    // The letter offset jumping is only for ASCII characters at present, and
    // our checks are all done in uppercase
    std::string nextLetter;
    std::wstring character = item->GetSortLabel().substr(0, 1);
    StringUtils::ToUpper(character);
    g_charsetConverter.wToUTF8(character, nextLetter);
    if (currentMatch != nextLetter)
    {
      currentMatch = nextLetter;
      m_letterOffsets.emplace_back(static_cast<int>(i), currentMatch);
    }
  }
}

unsigned int CGUIBaseContainer::GetRows() const
{
  return m_items.size();
}

inline float CGUIBaseContainer::Size() const
{
  return (m_orientation == HORIZONTAL) ? m_width : m_height;
}

int CGUIBaseContainer::ScrollCorrectionRange() const
{
  int range = m_itemsPerPage / 4;
  if (range <= 0) range = 1;
  return range;
}

void CGUIBaseContainer::ScrollToOffset(int offset)
{
  // Stop() can run between Process() calls (for example in FreeResources()).
  // A subsequent request from rest still needs its item-building frame.
  if (!m_scroller.IsScrolling())
    m_wasScrolling = false;
  int minOffset, maxOffset;
  if(GetOffsetRange(minOffset, maxOffset))
    offset = std::max(minOffset, std::min(offset, maxOffset));
  // A page or letter jump, or a selected item, that comes before the hold has seen the release
  // (or the next repeat overdue) is no part of it.
  if (m_glide.active && !m_glideMoves)
    EndHoldGlide();
  if (!m_tickMoves)
  {
    m_tick = HoldTick();
    m_skinTweens = SkinTweens();
  }
  float size = (m_layout) ? m_layout->Size(m_orientation) : 10.0f;
  int range = ScrollCorrectionRange();
  if (m_glide.active)
  {
    if (!m_glide.tracking || offset * size != m_glide.trackTarget)
    {
      m_scroller.TrackTo(offset * size);
      m_glide.tracking = true;
      m_glide.trackTarget = offset * size;
      m_glide.trackStep = m_glide.steps + 1;
    }
  }
  else if (m_tickMoves && m_tick.wholeTween)
  {
    // Skin: every tick adds the skin's whole tween over its own step to those still running.
    // A tween lasts as long as keeps the list on average ScrollCorrectionRange() items behind
    // at this speed (at most the skin's duration), so the list moves on without a jolt per
    // item and, when the ticks stop, slows down with the skin's tween.
    const float target = offset * size;
    if (m_skinTweens.parts.empty() || !m_scroller.IsTracking())
    {
      m_skinTweens = SkinTweens();
      m_skinTweens.target = m_scroller.GetValue();
      m_scroller.Stop(); // a scroll that has not moved yet, if this tick goes back to its start
    }
    if (target != m_skinTweens.target)
    {
      const float duration =
          std::max(m_tick.tickMs, std::min(range * m_tick.itemMs / m_tick.tweenLag,
                                           static_cast<float>(m_scroller.GetDuration())));
      const unsigned int now = CTimeUtils::GetFrameTime();
      auto& parts = m_skinTweens.parts;
      if (!parts.empty() && parts.back().start == now)
        parts.back().step += target - m_skinTweens.target; // another item of the same tick
      else
        parts.push_back({now, duration, target - m_skinTweens.target});
      m_skinTweens.target = target;
      if (m_tick.itemMs < m_tick.tickMs)
      {
        // A long list moves several items per tick. Skip what would leave it more than twice
        // the range behind, so the focused item stays in view.
        float left = 0;
        for (const auto& part : parts)
        {
          const float progress = std::min(1.0f, (now - part.start) / part.duration);
          left += part.step * (1 - m_scroller.GetTweenProgress(progress));
        }
        if (std::abs(left) > 2 * range * size)
        {
          const float keep = 2 * range * size / std::abs(left);
          for (auto& part : parts)
            part.step *= keep;
        }
      }
      m_scroller.TrackTo(target);
    }
  }
  else
  {
    // Kodi's own scrolling, Default ticks included.
    if (offset * size < m_scroller.GetValue() &&
        m_scroller.GetValue() - offset * size > size * range)
    { // scrolling up, and we're jumping more than 0.5 of a screen
      m_scroller.SetValue((offset + range) * size);
    }
    if (offset * size > m_scroller.GetValue() &&
        offset * size - m_scroller.GetValue() > size * range)
    { // scrolling down, and we're jumping more than 0.5 of a screen
      m_scroller.SetValue((offset - range) * size);
    }
    m_scroller.ScrollTo(offset * size);
  }
  m_lastScrollStartTimer.StartZero();
  if (!m_wasReset)
  {
    SetContainerMoving(offset - GetOffset());
    if (m_scroller.IsScrolling())
      m_scrollTimer.Start();
    else
      m_scrollTimer.Stop();
  }
  else
  {
    m_scrollTimer.Stop();
    m_scroller.Update(~0U);
  }
  SetOffset(offset);
}

void CGUIBaseContainer::SetAutoScrolling(const TiXmlNode *node)
{
  if (!node) return;
  const TiXmlElement *scroll = node->FirstChildElement("autoscroll");
  if (scroll)
  {
    scroll->Attribute("time", &m_autoScrollMoveTime);
    if (scroll->Attribute("reverse"))
      m_autoScrollIsReversed = true;
    if (scroll->FirstChild())
      m_autoScrollCondition = CServiceBroker::GetGUI()->GetInfoManager().Register(scroll->FirstChild()->ValueStr(), GetParentID());
  }
}

void CGUIBaseContainer::ResetAutoScrolling()
{
  m_autoScrollDelayTime = 0;
}

void CGUIBaseContainer::UpdateAutoScrolling(unsigned int currentTime)
{
  if (m_autoScrollCondition && m_autoScrollCondition->Get(INFO::DEFAULT_CONTEXT))
  {
    if (m_lastRenderTime)
      m_autoScrollDelayTime += currentTime - m_lastRenderTime;
    if (m_autoScrollDelayTime > (unsigned int)m_autoScrollMoveTime && !m_scroller.IsScrolling())
    { // delay is finished - start moving
      m_autoScrollDelayTime = 0;
      // Move up or down whether reversed moving is true or false
      m_autoScrollIsReversed ? MoveUp(true) : MoveDown(true);
    }
  }
  else
    ResetAutoScrolling();
}

void CGUIBaseContainer::SetContainerMoving(int direction)
{
  if (direction)
    CServiceBroker::GetGUI()->GetInfoManager().GetInfoProviders().GetGUIControlsInfoProvider().SetContainerMoving(GetID(), direction > 0, m_scroller.IsScrolling());
}

void CGUIBaseContainer::UpdateScrollOffset(unsigned int currentTime)
{
  if (m_scroller.Update(currentTime))
    MarkDirtyRegion();
  else if (m_lastScrollStartTimer.IsRunning() && m_lastScrollStartTimer.GetElapsedMilliseconds() >= SCROLLING_GAP)
  {
    m_scrollTimer.Stop();
    m_lastScrollStartTimer.Stop();
    SetCursor(GetCursor());
  }
}

bool CGUIBaseContainer::GetDrawRange(int& firstItem, float& firstPos, float& endPos) const
{
  const float size = m_layout->Size(m_orientation);
  if (!(size > 0))
    return false;

  // Items processed and drawn: from the viewport at the lower of the current
  // scroll value and the scroll target to the viewport at the higher, plus the
  // same preload on both sides. A step's new item enters in the frame it is
  // requested, before its scroll starts, whatever the direction.
  const float value = m_scroller.GetValue();
  const float target = GetOffset() * size;
  const int cache = GetCacheCount() / 2;
  firstItem = static_cast<int>(std::floor(std::min(value, target) / size)) - cache;

  const CPoint origin = CPoint(m_posX, m_posY) + m_renderOffset;
  firstPos = (m_orientation == VERTICAL) ? origin.y : origin.x;
  endPos = (m_orientation == VERTICAL) ? m_posY + m_height : m_posX + m_width;

  // A pan can leave the selected item before the range. Account for its extra
  // size here only when the item walk will not encounter it.
  firstPos += firstItem * size - value;
  if (GetOffset() + GetCursor() < firstItem)
    firstPos += m_focusedLayout->Size(m_orientation) - size;
  endPos += std::max(value, target) - value + cache * size;
  return true;
}

int CGUIBaseContainer::CorrectOffset(int offset, int cursor) const
{
  return offset + cursor;
}

void CGUIBaseContainer::Reset()
{
  m_glide = HoldGlide();
  m_tick = HoldTick();
  m_skinTweens = SkinTweens();
  m_wasReset = true;
  m_items.clear();
  m_lastItem.reset();
  ResetAutoScrolling();
  m_lastPageControlOffset.reset();
}

void CGUIBaseContainer::LoadLayout(TiXmlElement *layout)
{
  TiXmlElement *itemElement = layout->FirstChildElement("itemlayout");
  while (itemElement)
  { // we have a new item layout
    m_layouts.emplace_back();
    m_layouts.back().LoadLayout(itemElement, GetParentID(), false, m_width, m_height);
    itemElement = itemElement->NextSiblingElement("itemlayout");
    m_layouts.back().SetParentControl(this);
  }
  itemElement = layout->FirstChildElement("focusedlayout");
  while (itemElement)
  { // we have a new item layout
    m_focusedLayouts.emplace_back();
    m_focusedLayouts.back().LoadLayout(itemElement, GetParentID(), true, m_width, m_height);
    itemElement = itemElement->NextSiblingElement("focusedlayout");
    m_focusedLayouts.back().SetParentControl(this);
  }
}

void CGUIBaseContainer::LoadListProvider(TiXmlElement *content, int defaultItem, bool defaultAlways)
{
  // content is the container's own element; the tag only matters for list provider content
  XMLUtils::GetBoolean(content, "resetonrefresh", m_resetOnRefresh);
  m_listProvider = IListProvider::Create(content, GetParentID());
  if (m_listProvider)
    m_listProvider->SetDefaultItem(defaultItem, defaultAlways);
}

void CGUIBaseContainer::SetListProvider(std::unique_ptr<IListProvider> provider)
{
  m_listProvider = std::move(provider);
  UpdateListProvider(true);
}

void CGUIBaseContainer::SetRenderOffset(const CPoint &offset)
{
  m_renderOffset = offset;
}

void CGUIBaseContainer::FreeMemory(int keepStart, int keepEnd)
{
  if (keepStart < keepEnd)
  { // remove before keepStart and after keepEnd
    for (int i = 0; i < keepStart && i < (int)m_items.size(); ++i)
      if (m_items[i]->HasLayouts())
        m_items[i]->FreeMemory();
    for (int i = std::max(keepEnd + 1, 0); i < (int)m_items.size(); ++i)
      if (m_items[i]->HasLayouts())
        m_items[i]->FreeMemory();
  }
  else
  { // wrapping
    for (int i = std::max(keepEnd + 1, 0); i < keepStart && i < (int)m_items.size(); ++i)
      if (m_items[i]->HasLayouts())
        m_items[i]->FreeMemory();
  }
}

bool CGUIBaseContainer::InsideLayout(const CGUIListItemLayout *layout, const CPoint &point) const
{
  if (!layout) return false;
  if ((m_orientation == VERTICAL && (layout->Size(HORIZONTAL) > 1) && point.x > layout->Size(HORIZONTAL)) ||
      (m_orientation == HORIZONTAL && (layout->Size(VERTICAL) > 1)&& point.y > layout->Size(VERTICAL)))
    return false;
  return true;
}

#ifdef _DEBUG
void CGUIBaseContainer::DumpTextureUse()
{
  CLog::Log(LOGDEBUG, "{} for container {}", __FUNCTION__, GetID());
  for (unsigned int i = 0; i < m_items.size(); ++i)
  {
    std::shared_ptr<CGUIListItem> item = m_items[i];
    if (item->GetFocusedLayout()) item->GetFocusedLayout()->DumpTextureUse();
    if (item->GetLayout()) item->GetLayout()->DumpTextureUse();
  }
}
#endif

bool CGUIBaseContainer::GetCondition(int condition, int data) const
{
  switch (condition)
  {
  case CONTAINER_ROW:
    return (m_orientation == VERTICAL) ? (GetCursor() == data) : true;
  case CONTAINER_COLUMN:
    return (m_orientation == HORIZONTAL) ? (GetCursor() == data) : true;
  case CONTAINER_POSITION:
    return (GetCursor() == data);
  case CONTAINER_HAS_NEXT:
    return (HasNextPage());
  case CONTAINER_HAS_PREVIOUS:
    return (HasPreviousPage());
  case CONTAINER_HAS_PARENT_ITEM:
    return (m_items.size() && m_items[0]->IsFileItem() && (std::static_pointer_cast<CFileItem>(m_items[0]))->IsParentFolder());
  case CONTAINER_SUBITEM:
    {
      CGUIListItemLayout *layout = GetFocusedLayout();
      return layout ? (layout->GetFocusedItem() == (unsigned int)data) : false;
    }
  case CONTAINER_SCROLLING:
    return ((m_scrollTimer.IsRunning() && m_scrollTimer.GetElapsedMilliseconds() > std::max(m_scroller.GetDuration(), SCROLLING_THRESHOLD)) || m_pageChangeTimer.IsRunning());
  case CONTAINER_ISUPDATING:
    return (m_listProvider) ? m_listProvider->IsUpdating() : false;
  default:
    return false;
  }
}

void CGUIBaseContainer::GetCurrentLayouts()
{
  m_layout = NULL;
  for (auto &layout : m_layouts)
  {
    if (layout.CheckCondition())
    {
      m_layout = &layout;
      break;
    }
  }
  if (!m_layout && !m_layouts.empty())
    m_layout = &m_layouts.front(); // failsafe

  m_focusedLayout = NULL;
  for (auto &layout : m_focusedLayouts)
  {
    if (layout.CheckCondition())
    {
      m_focusedLayout = &layout;
      break;
    }
  }
  if (!m_focusedLayout && !m_focusedLayouts.empty())
    m_focusedLayout = &m_focusedLayouts.front(); // failsafe
}

bool CGUIBaseContainer::HasNextPage() const
{
  return false;
}

bool CGUIBaseContainer::HasPreviousPage() const
{
  return false;
}

std::string CGUIBaseContainer::GetLabel(int info) const
{
  std::string label;
  switch (info)
  {
  case CONTAINER_NUM_PAGES:
    label = std::to_string((GetRows() + m_itemsPerPage - 1) / m_itemsPerPage);
    break;
  case CONTAINER_CURRENT_PAGE:
    label = std::to_string(GetCurrentPage());
    break;
  case CONTAINER_POSITION:
    label = std::to_string(GetCursor());
    break;
  case CONTAINER_CURRENT_ITEM:
    {
      if (m_items.size() && m_items[0]->IsFileItem() && (std::static_pointer_cast<CFileItem>(m_items[0]))->IsParentFolder())
        label = std::to_string(GetSelectedItem());
      else
        label = std::to_string(GetSelectedItem() + 1);
    }
    break;
  case CONTAINER_NUM_ALL_ITEMS:
  case CONTAINER_NUM_ITEMS:
    {
      unsigned int numItems = GetNumItems();
      if (info == CONTAINER_NUM_ITEMS && numItems && m_items[0]->IsFileItem() && (std::static_pointer_cast<CFileItem>(m_items[0]))->IsParentFolder())
        label = std::to_string(numItems - 1);
      else
        label = std::to_string(numItems);
    }
    break;
  case CONTAINER_NUM_NONFOLDER_ITEMS:
    {
      int numItems = 0;
      for (const auto& item : m_items)
      {
        if (!item->m_bIsFolder)
          numItems++;
      }
      label = std::to_string(numItems);
    }
    break;
  default:
    break;
  }
  return label;
}

int CGUIBaseContainer::GetCurrentPage() const
{
  if (GetOffset() + m_itemsPerPage >= (int)GetRows())  // last page
    return (GetRows() + m_itemsPerPage - 1) / m_itemsPerPage;
  return GetOffset() / m_itemsPerPage + 1;
}

void CGUIBaseContainer::GetCacheOffsets(int &cacheBefore, int &cacheAfter) const
{
  if (m_scroller.IsScrollingDown())
  {
    cacheBefore = 0;
    cacheAfter = m_cacheItems;
  }
  else if (m_scroller.IsScrollingUp())
  {
    cacheBefore = m_cacheItems;
    cacheAfter = 0;
  }
  else
  {
    cacheBefore = m_cacheItems / 2;
    cacheAfter = m_cacheItems / 2;
  }
}

void CGUIBaseContainer::SetCursor(int cursor)
{
  if (m_cursor != cursor)
    MarkDirtyRegion();
  m_cursor = cursor;
}

void CGUIBaseContainer::SetOffset(int offset)
{
  if (m_offset != offset)
    MarkDirtyRegion();
  m_offset = offset;
}

bool CGUIBaseContainer::CanFocus() const
{
  if (CGUIControl::CanFocus())
  {
    /*
     We allow focus if we have items available or if we have a list provider
     that's in the process of updating.
     */
    return !m_items.empty() || (m_listProvider && m_listProvider->IsUpdating());
  }
  return false;
}

void CGUIBaseContainer::OnFocus()
{
  if (m_listProvider && m_listProvider->AlwaysFocusDefaultItem())
    SelectItem(m_listProvider->GetDefaultItem());

  if (m_focusActions.HasAnyActions())
    m_focusActions.ExecuteActions(GetID(), GetParentID());

  CGUIControl::OnFocus();
}

void CGUIBaseContainer::OnUnFocus()
{
  if (m_unfocusActions.HasAnyActions())
    m_unfocusActions.ExecuteActions(GetID(), GetParentID());

  CGUIControl::OnUnFocus();
}
