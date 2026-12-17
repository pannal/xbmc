/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

/*!
\file GUIListContainer.h
\brief
*/

#include "GUIAction.h"
#include "IGUIContainer.h"
#include "utils/Stopwatch.h"

#include <list>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

/*!
 \ingroup controls
 \brief
 */

class IListProvider;
class TiXmlNode;
class CGUIListItemLayout;

class CGUIBaseContainer : public IGUIContainer
{
public:
  CGUIBaseContainer(int parentID, int controlID, float posX, float posY, float width, float height, ORIENTATION orientation, const CScroller& scroller, int preloadItems);
  explicit CGUIBaseContainer(const CGUIBaseContainer& other);
  ~CGUIBaseContainer(void) override;

  bool OnAction(const CAction &action) override;
  void OnDown() override;
  void OnUp() override;
  void OnLeft() override;
  void OnRight() override;
  bool OnMouseOver(const CPoint &point) override;
  bool CanFocus() const override;
  bool OnMessage(CGUIMessage& message) override;
  void SetFocus(bool bOnOff) override;
  void AllocResources() override;
  void FreeResources(bool immediately = false) override;
  void UpdateVisibility(const CGUIListItem *item = NULL) override;
  void AssignDepth() override;

  virtual unsigned int GetRows() const;

  virtual bool HasNextPage() const;
  virtual bool HasPreviousPage() const;

  void SetPageControl(int id);

  std::string GetDescription() const override;
  void SaveStates(std::vector<CControlState> &states) override;
  virtual int GetSelectedItem() const;
  /*! \brief First item and slot count drawn for the current viewport and its scroll target,
   *  preloaded items included. */
  virtual std::pair<int, int> GetVisibleItemRange() const;

  void DoProcess(unsigned int currentTime, CDirtyRegionList &dirtyregions) override;
  void Process(unsigned int currentTime, CDirtyRegionList &dirtyregions) override;

  void LoadLayout(TiXmlElement *layout);
  void LoadListProvider(TiXmlElement *content, int defaultItem, bool defaultAlways);

  std::shared_ptr<CGUIListItem> GetListItem(int offset, unsigned int flag = 0) const override;

  bool GetCondition(int condition, int data) const override;
  std::string GetLabel(int info) const override;

  /*! \brief Set the list provider for this container (for python).
   \param provider the list provider to use for this container.
   */
  void SetListProvider(std::unique_ptr<IListProvider> provider);

  /*! \brief Set the offset of the first item in the container from the container's position
   Useful for lists/panels where the focused item may be larger than the non-focused items and thus
   normally cut off from the clipping window defined by the container's position + size.
   \param offset CPoint holding the offset in skin coordinates.
   */
  void SetRenderOffset(const CPoint &offset);

  void SetClickActions(const CGUIAction& clickActions) { m_clickActions = clickActions; }
  void SetFocusActions(const CGUIAction& focusActions) { m_focusActions = focusActions; }
  void SetUnFocusActions(const CGUIAction& unfocusActions) { m_unfocusActions = unfocusActions; }

  void SetAutoScrolling(const TiXmlNode *node);
  void ResetAutoScrolling();
  void UpdateAutoScrolling(unsigned int currentTime);

#ifdef _DEBUG
  void DumpTextureUse() override;
#endif
protected:
  EVENT_RESULT OnMouseEvent(const CPoint& point, const KODI::MOUSE::CMouseEvent& event) override;
  bool OnClick(int actionID);

  virtual void ProcessItem(float posX,
                           float posY,
                           std::shared_ptr<CGUIListItem>& item,
                           bool focused,
                           unsigned int currentTime,
                           CDirtyRegionList& dirtyregions);

  void Render() override;
  virtual void RenderItem(float posX, float posY, CGUIListItem *item, bool focused);
  virtual void Scroll(int amount);
  virtual bool MoveDown(bool wrapAround);
  virtual bool MoveUp(bool wrapAround);
  virtual bool GetOffsetRange(int &minOffset, int &maxOffset) const;
  virtual void ValidateOffset();
  virtual int  CorrectOffset(int offset, int cursor) const;
  virtual void UpdateLayout(bool refreshAllItems = false);
  virtual void SetPageControlRange();
  virtual void UpdatePageControl(int offset);
  virtual void CalculateLayout();
  virtual void SelectItem(int item) {}
  virtual bool SelectItemFromPoint(const CPoint& point) { return false; }
  virtual int GetCursorFromPoint(const CPoint& point, CPoint* itemPoint = NULL) const { return -1; }
  virtual void Reset();
  virtual size_t GetNumItems() const { return m_items.size(); }
  virtual int GetCurrentPage() const;
  bool InsideLayout(const CGUIListItemLayout *layout, const CPoint &point) const;
  void OnFocus() override;
  void OnUnFocus() override;
  void UpdateListProvider(bool forceRefresh = false);

  int ScrollCorrectionRange() const;
  inline float Size() const;
  void FreeMemory(int keepStart, int keepEnd);
  void GetCurrentLayouts();
  CGUIListItemLayout *GetFocusedLayout() const;

  CPoint m_renderOffset; ///< \brief render offset of the first item in the list \sa SetRenderOffset

  float m_analogScrollCount;
  unsigned int m_lastHoldTime;

  ORIENTATION m_orientation;
  int m_itemsPerPage;

  std::vector<std::shared_ptr<CGUIListItem>> m_items;
  typedef std::vector<std::shared_ptr<CGUIListItem>>::iterator iItems;
  std::shared_ptr<CGUIListItem> m_lastItem;

  int m_pageControl;
  std::optional<int>
      m_lastPageControlOffset; // cached offset to avoid redundant page control messages

  std::list<CGUIListItemLayout> m_layouts;
  std::list<CGUIListItemLayout> m_focusedLayouts;

  CGUIListItemLayout* m_layout{nullptr};
  CGUIListItemLayout* m_focusedLayout{nullptr};
  bool m_layoutCondition = false;
  bool m_focusedLayoutCondition = false;

  virtual void ScrollToOffset(int offset);
  void SetContainerMoving(int direction);
  void UpdateScrollOffset(unsigned int currentTime);
  // The first item to process and draw, its position and the position the
  // items end at; false for a nonpositive item size
  bool GetDrawRange(int& firstItem, float& firstPos, float& endPos) const;

  CScroller m_scroller;
  // Whether the scroller was running at the end of the previous Process()
  bool m_wasScrolling{false};

  // Setting lookandfeel.smoothholdscroll and its children: how a held move key scrolls.
  enum class HoldScroll
  {
    OFF, // the hold path as it always was
    DEFAULT, // one item per tick, scrolled to as Kodi scrolls to an item
    GLIDE, // the list travels the items granted at an even speed
    SKIN // one item per tick, each adding the skin's whole tween over that item
  };
  struct HoldScrollSetting
  {
    HoldScroll style = HoldScroll::OFF;
    float itemsPerSecond = 30; // top speed (ramp) or speed (fixed)
    bool ramp = true;
    unsigned int rampMs = 3000; // hold time at which a ramp reaches the top speed
    int startPerSecond = 10; // speed a ramp starts at
  };
  HoldScrollSetting GetHoldScrollSetting() const;
  // Items per second of a ramp from start to top when the key has been held for held ms: top at
  // rampMs. rampFrom is the hold time of the first repeat.
  static float HoldRampSpeed(float held, float rampFrom, float start, float top, float rampMs);

  // A held move key with ticks (HoldScroll::DEFAULT, SKIN): while the key's repeats keep
  // coming, the focus moves one item every few frames (a tick), at the speed set, whatever
  // the remote's own repeat rate.
  struct HoldTick
  {
    bool active = false;
    bool wholeTween = false; // SKIN: every tick adds the skin's whole tween
    int direction = 0; // +1 down/right, -1 up/left
    int actionId = 0; // move action held, for its sound
    float frameMs = 0; // GUI frame period
    float frames = 0; // frames between ticks, before rounding
    float topFrames = 0; // frames between ticks at the speed set
    float rampStep = 0; // frames taken off per tick while ramping up (0: fixed speed)
    // Ramp from below 10 or to above 30 items per second: from startSpeed (0: rampStep applies) to
    // topSpeed, in items per second, reached when the key has been held for rampMs since keyDown.
    float startSpeed = 0;
    float topSpeed = 0;
    unsigned int rampMs = 0;
    unsigned int rampFrom = 0; // hold time of the first repeat
    unsigned int keyDown = 0;
    unsigned int lastTick = 0; // frame time of the last tick
    float tickMs = 0; // time from this tick to the next
    float itemMs = 0; // time per item: below tickMs when ticks move more than one item
    float due = 0; // part of an item a tick above 30 items per second left for the next one
    float tweenLag = 1; // SKIN: part of its distance the skin's tween is behind on average
    unsigned int lastRepeat = 0;
    float interval = 0; // estimated ms between repeats
    float lastGap = 0; // ms between the last two repeats, 0 before the second one
    unsigned int keyReleases = 0; // input manager release count when the hold started
  };
  HoldTick m_tick;
  bool m_tickMoves = false; // a tick moves the focus (ScrollToOffset is part of it)
  void HoldTickRepeat(const CAction& action, const HoldScrollSetting& hold, unsigned int now);
  void UpdateHoldTick(unsigned int currentTime);
  // Moves the focus one item (more above 30 items per second) and schedules the next tick: false
  // at the end of the list.
  bool HoldTickMove(unsigned int now);

  // SKIN: the skin's tweens of the ticks still running, each over its own step. What they
  // have still to cover is how far the list is behind their target.
  struct SkinTweens
  {
    struct Part
    {
      unsigned int start = 0; // frame time it started
      float duration = 0; // ms
      float step = 0; // scroll distance it covers
    };
    std::vector<Part> parts;
    float target = 0; // scroll value the parts end at
  };
  SkinTweens m_skinTweens;
  void UpdateSkinTweens(unsigned int currentTime);

  // A held move key with the glide (HoldScroll::GLIDE): the items its repeats grant are
  // travelled at a constant speed instead of one eased step per repeat.
  struct HoldGlide
  {
    bool active = false;
    int direction = 0; // +1 down/right, -1 up/left
    float position = 0; // items travelled since the glide started
    float goal = 0; // items granted
    float speed = 0; // items per ms
    float moving = 0; // items per ms travelled in the last update
    float rate = 0; // items granted per ms, smoothed
    float interval = 0; // estimated ms between repeats
    float lastGap = 0; // ms between the last two repeats, 0 before the second one
    float trackTarget = 0; // scroll value the last offset step went to
    int trackStep = 0; // glide position at which the scroller reaches trackTarget
    bool tracking = false;
    unsigned int lastGrant = 0;
    unsigned int lastUpdate = 0;
    int steps = 0; // items moved
    unsigned int keyReleases = 0; // input manager release count when the glide started
    int actionId = 0; // move action held, for its sound
    unsigned int rampFrom = 0; // hold time of the first repeat
    bool released = false; // the key was let go, or no repeat came until overdue
    bool stopping = false; // slowing down to stopAt
    float stopFrom = 0; // position the slow-down started at
    float stopAt = 0; // whole item it ends on
    float stopTime = 0; // ms it takes
    unsigned int stopStart = 0;
  };
  HoldGlide m_glide;
  bool m_glideMoves = false; // the glide moves the focus (ScrollToOffset is part of it)
  unsigned int m_lastMoveTime = 0;
  void GlideGrant(int direction,
                  float items,
                  unsigned int now,
                  unsigned int firstInterval,
                  int actionId,
                  float minSpeed);
  void UpdateHoldGlide(unsigned int currentTime);
  // Starts slowing a glide down to a stop on a whole item: the key was let go, or its next
  // repeat is late.
  void BeginGlideStop();
  // Ends a glide at once (another action takes over): the list slows down onto the focused
  // item with the skin's tween.
  void EndHoldGlide();
  // Ends a glide or tick hold before an action other than a move key, such as a page or letter
  // jump that only moves the cursor within the page.
  void EndHoldFor(const CAction& action);

  std::unique_ptr<IListProvider> m_listProvider;

  // <resetonrefresh>: when the content changes while the container has no focus, show it from
  // the first item instead of following the previously selected one
  bool m_resetOnRefresh{false};

  bool m_wasReset;  // true if we've received a Reset message until we've rendered once.  Allows
                    // us to make sure we don't tell the infomanager that we've been moving when
                    // the "movement" was simply due to the list being repopulated (thus cursor position
                    // changing around)

  void UpdateScrollByLetter();
  void GetCacheOffsets(int &cacheBefore, int &cacheAfter) const;
  int GetCacheCount() const { return m_cacheItems; }
  bool ScrollingDown() const { return m_scroller.IsScrollingDown(); }
  bool ScrollingUp() const { return m_scroller.IsScrollingUp(); }
  void OnNextLetter();
  void OnPrevLetter();
  void OnJumpLetter(const std::string& letter, bool skip = false);
  void OnJumpSMS(int letter);
  std::vector< std::pair<int, std::string> > m_letterOffsets;

  /*! \brief Set the cursor position
   Should be used by all base classes rather than directly setting it, as
   this also marks the control as dirty (if needed)
   */
  virtual void SetCursor(int cursor);
  inline int GetCursor() const { return m_cursor; }

  /*! \brief Set the container offset
   Should be used by all base classes rather than directly setting it, as
   this also marks the control as dirty (if needed)
   */
  void SetOffset(int offset);
  /*! \brief Returns the index of the first visible row
   returns the first row. This may be outside of the range of available items. Use GetItemOffset() to retrieve the first visible item in the list.
   \sa GetItemOffset
  */
  inline int GetOffset() const { return m_offset; }
  /*! \brief Returns the index of the first visible item
   returns the first visible item. This will always be in the range of available items. Use GetOffset() to retrieve the first visible row in the list.
   \sa GetOffset
  */
  inline int GetItemOffset() const { return CorrectOffset(GetOffset(), 0); }

  // autoscrolling
  INFO::InfoPtr m_autoScrollCondition;
  int           m_autoScrollMoveTime;   // time between to moves
  unsigned int  m_autoScrollDelayTime;  // current offset into the delay
  bool          m_autoScrollIsReversed; // scroll backwards

  unsigned int m_lastRenderTime;

  struct RENDERITEM
  {
    float posX;
    float posY;
    std::shared_ptr<CGUIListItem> item;
    bool focused;
  };

  // Both callers rebuild from current geometry; never reuse an earlier frame's list.
  virtual void BuildRenderItems(std::vector<RENDERITEM>& renderItems) const;
  CGUIListItemLayout* GetRenderLayout(CGUIListItem* item, bool focused) const;

  // Cached render items to avoid per-frame vector allocation
  mutable std::vector<RENDERITEM> m_renderItems;

private:
  // Capacity only; AssignDepth releases all item references before returning.
  std::vector<RENDERITEM> m_depthItems;

  bool OnContextMenu();

  int m_cursor;
  int m_offset;
  int m_cacheItems;
  CStopWatch m_scrollTimer;
  CStopWatch m_lastScrollStartTimer;
  CStopWatch m_pageChangeTimer;

  CGUIAction m_clickActions;
  CGUIAction m_focusActions;
  CGUIAction m_unfocusActions;

  // letter match searching
  CStopWatch m_matchTimer;
  std::string m_match;
  float m_scrollItemsPerFrame;
  static const int letter_match_timeout = 1000;

  bool m_gestureActive = false;

  // early inertial scroll cancellation
  bool m_waitForScrollEnd = false;
  float m_lastScrollValue = 0.0f;
};


