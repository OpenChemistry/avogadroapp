/******************************************************************************
  This source file is part of the Avogadro project.
  This source code is released under the 3-Clause BSD License, (see "LICENSE").
******************************************************************************/

#include "savedstate.h"

#include <avogadro/qtgui/molecule.h>
#include <avogadro/qtgui/rwmolecule.h>

#include <QtCore/QTimer>
#include <QtGui/QUndoStack>

namespace Avogadro {

SavedState* SavedState::of(QtGui::Molecule* molecule)
{
  auto* state =
    molecule->findChild<SavedState*>(QString(), Qt::FindDirectChildrenOnly);
  return state != nullptr ? state : new SavedState(molecule);
}

SavedState::SavedState(QtGui::Molecule* molecule)
  : QObject(molecule), m_stack(molecule->undoMolecule()->undoStack())
{
  connect(molecule, &QtGui::Molecule::changed, this,
          &SavedState::moleculeChanged);
  // Emitted for every push (merged ones too), undo and redo, but not for what
  // is pushed while a macro is open.
  connect(&m_stack, &QUndoStack::indexChanged, this, &SavedState::stackMoved);
}

bool SavedState::isCurrent() const
{
  return m_stack.isClean();
}

void SavedState::settle()
{
  const bool notACommand = m_changed && !m_stackMoved && !isMacroOpen();
  m_changed = false;
  m_stackMoved = false;
  if (notACommand)
    m_stack.resetClean();
}

void SavedState::beginWrite()
{
  settle();
  m_changedSinceWrite = false;
}

bool SavedState::writeSucceeded()
{
  // Qt refuses to mark a state inside a macro, so forget the old one first.
  m_stack.resetClean();
  if (!m_changedSinceWrite)
    m_stack.setClean();
  m_changed = false;
  m_stackMoved = false;
  return m_stack.isClean();
}

void SavedState::forget()
{
  m_stack.resetClean();
}

void SavedState::moleculeChanged(unsigned int changes)
{
  // Selecting atoms does not modify the document.
  const unsigned int selection = QtGui::Molecule::Selection;
  if (m_ignoreChanges || (changes & ~selection) == 0)
    return;
  scheduleSettle();
  m_changed = true;
  m_changedSinceWrite = true;
}

void SavedState::stackMoved()
{
  scheduleSettle();
  m_stackMoved = true;
  m_changedSinceWrite = true;
}

void SavedState::scheduleSettle()
{
  // Whether a command is pushed before or after the molecule reports the
  // change varies, so decide once both had the chance to happen.
  if (!m_changed && !m_stackMoved)
    QTimer::singleShot(0, this, &SavedState::settle);
}

bool SavedState::isMacroOpen() const
{
  // QUndoStack does not say, but while a macro is open it denies being clean
  // and having anything to undo or redo.
  const int index = m_stack.index();
  return (index > 0 && !m_stack.canUndo()) ||
         (index < m_stack.count() && !m_stack.canRedo()) ||
         (index == m_stack.cleanIndex() && !m_stack.isClean());
}

} // namespace Avogadro
