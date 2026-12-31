/******************************************************************************
  This source file is part of the Avogadro project.
  This source code is released under the 3-Clause BSD License, (see "LICENSE").
******************************************************************************/

#ifndef AVOGADRO_SAVEDSTATE_H
#define AVOGADRO_SAVEDSTATE_H

#include <QtCore/QObject>

class QUndoStack;

namespace Avogadro {

namespace QtGui {
class Molecule;
}

/**
 * @brief The SavedState class tracks which state of a molecule's undo stack
 * matches its file, as the stack's clean index.
 *
 * Undoing cannot revert a change that is not an undo command. Such a change
 * gives up the saved state, so that no undo or redo claims to return to it.
 *
 * A change counts as a command if the stack moved before control returned to
 * the event loop, or if a macro is open.
 */
class SavedState : public QObject
{
  Q_OBJECT
public:
  /**
   * @return The tracker of @a molecule, which owns it. Created (with the
   * current state as the saved one) on first use.
   */
  static SavedState* of(QtGui::Molecule* molecule);

  /** @return True if undo and redo have led back to the saved state. */
  bool isCurrent() const;

  /**
   * Account for the changes seen so far. Call before an undo or redo, which
   * would otherwise pass for the command behind them.
   */
  void settle();

  /**
   * Whether to disregard what the molecule reports, for when that is not an
   * edit (plugins setting up a molecule that is shown).
   */
  void setIgnoreChanges(bool ignore) { m_ignoreChanges = ignore; }

  /**
   * A write of the current state starts. The saved state stays what it was
   * until writeSucceeded(): a failed write may leave the old file as it was,
   * and the stack cannot go back to an earlier clean index.
   */
  void beginWrite();

  /**
   * The state at beginWrite() is now in the file.
   * @return True if that is still the current state. If the molecule changed
   * meanwhile, no state on the stack is known to match the file.
   */
  bool writeSucceeded();

  /** The file may no longer match any state on the stack. */
  void forget();

private:
  explicit SavedState(QtGui::Molecule* molecule);

  void moleculeChanged(unsigned int changes);
  void stackMoved();
  void scheduleSettle();
  bool isMacroOpen() const;

  QUndoStack& m_stack;
  bool m_ignoreChanges = false;
  bool m_changed = false;           // since the last settle()
  bool m_stackMoved = false;        // since the last settle()
  bool m_changedSinceWrite = false; // since the last beginWrite()
};

} // namespace Avogadro

#endif // AVOGADRO_SAVEDSTATE_H
