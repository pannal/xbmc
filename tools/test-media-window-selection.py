#!/usr/bin/env python3
"""Exercise the media list's GUI_MSG_CLICKED handler with a stub selection callback."""

import os
from pathlib import Path
import shlex
import subprocess
import tempfile


xbmc = Path(__file__).resolve().parents[1] / "xbmc"
source = (xbmc / "windows/GUIMediaWindow.cpp").read_text()
clicked = source.index("case GUI_MSG_CLICKED:", source.index("bool CGUIMediaWindow::OnMessage("))
start = source.index("if (m_viewControl.HasControl(iControl))", clicked)
end = source.index("case GUI_MSG_SETFOCUS:", start)

# The extracted branch includes the end of the case block and its break.
program = r"""
#include "input/actions/ActionIDs.h"
#include <cassert>
#include <initializer_list>

struct Message
{
  int action;
  int GetParam1() const { return action; }
};

struct View
{
  int item = 3;
  int GetSelectedItem() const { return item; }
  bool HasControl(int id) const { return id == 50; }
} m_viewControl;

int selections = 0, popups = 0;
bool refreshed;
bool OnSelect(int item)
{
  assert(item == 3);
  ++selections;
  // Movie Info can start fullscreen playback without refreshing metadata.
  return refreshed;
}
void OnPopupMenu(int item)
{
  assert(item == 3);
  ++popups;
}

bool Click(int iControl, Message message)
{
  switch (1)
  {
    case 1:
    {
""" + source[start:end] + r"""
  }
  return false;
}

int main()
{
  for (bool changed : {false, true})
  {
    refreshed = changed;
    for (int action : {ACTION_SELECT_ITEM, ACTION_MOUSE_LEFT_CLICK})
    {
      selections = 0;
      assert(Click(50, {action})); // Unhandled actions can reach the new player.
      assert(selections == 1 && popups == 0);
    }
  }
  assert(Click(50, {ACTION_CONTEXT_MENU}));
  assert(!Click(50, {ACTION_MOVE_DOWN}));
  assert(!Click(51, {ACTION_SELECT_ITEM}));
  m_viewControl.item = -1;
  assert(!Click(50, {ACTION_SELECT_ITEM}));
  assert(selections == 1 && popups == 1);
}
"""

with tempfile.TemporaryDirectory() as work:
    binary = Path(work) / "selection"
    compiler = shlex.split(os.environ.get("CXX", "c++"))
    subprocess.run(compiler + ["-std=c++17", "-I", xbmc, "-x", "c++", "-", "-o", binary],
                   input=program, text=True, check=True)
    subprocess.run([binary], cwd=work, check=True)
print("Media window selection handling: PASS")
