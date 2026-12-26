// Linux: there is no taskbar progress API to drive, so values are only tracked.
#include "taskprogressmanager.h"
#include <QMutexLocker>

namespace MOBase
{
TaskProgressManager& TaskProgressManager::instance()
{
  static TaskProgressManager manager;
  return manager;
}
void TaskProgressManager::forgetMe(quint32 id)
{
  QMutexLocker lock(&m_Mutex);
  m_Percentages.erase(id);
}
void TaskProgressManager::updateProgress(quint32 id, qint64 value, qint64 max)
{
  QMutexLocker lock(&m_Mutex);
  if (value >= max)
    m_Percentages.erase(id);
  else
    m_Percentages[id] = {QTime::currentTime(), max ? value * 100 / max : 0};
}
quint32 TaskProgressManager::getId()
{
  QMutexLocker lock(&m_Mutex);
  return m_NextId++;
}
void TaskProgressManager::showProgress() {}
bool TaskProgressManager::tryCreateTaskbar() { return false; }
TaskProgressManager::TaskProgressManager()
    : m_NextId(1), m_CreateTries(0), m_WinId(nullptr)
{}
}  // namespace MOBase
