/******************************************************************************
 This source file is part of the Avogadro project.
 This source code is released under the 3-Clause BSD License, (see "LICENSE").
******************************************************************************/

#include "mainwindow.h"

#include "aboutdialog.h"
#include "avogadroappconfig.h"
#include "backgroundfileformat.h"
#include "crashreporter.h"
#include "exportcopy.h"
#include "menubuilder.h"
#include "renderingdialog.h"
#include "savedstate.h"
#include "targetregistry.h"
#include "tdxcontroller.h"
#include "tooltipfilter.h"
#include "viewfactory.h"

#include <avogadro/core/avogadrocore.h>
#include <avogadro/core/elements.h>
#include <avogadro/core/variant.h>
#include <avogadro/io/cjsonformat.h>
#include <avogadro/io/cmlformat.h>
#include <avogadro/io/compression.h>
#include <avogadro/io/fileformat.h>
#include <avogadro/io/fileformatmanager.h>
#include <avogadro/qtgui/colortheme.h>
#include <avogadro/qtgui/customelementdialog.h>
#include <avogadro/qtgui/extensionplugin.h>
#include <avogadro/qtgui/fileformatdialog.h>
#include <avogadro/qtgui/layermodel.h>
#include <avogadro/qtgui/molecule.h>
#include <avogadro/qtgui/moleculemodel.h>
#include <avogadro/qtgui/multiviewwidget.h>
#include <avogadro/qtgui/packagemanager.h>
#include <avogadro/qtgui/periodictableview.h>
#include <avogadro/qtgui/richtextdelegate.h>
#include <avogadro/qtgui/rwmolecule.h>
#include <avogadro/qtgui/sceneplugin.h>
#include <avogadro/qtgui/scenepluginmodel.h>
#include <avogadro/qtgui/toolplugin.h>
#include <avogadro/qtgui/utilities.h>
#include <avogadro/qtopengl/activeobjects.h>
#include <avogadro/qtopengl/glwidget.h>
#include <avogadro/qtopengl/imagesizedialog.h>
#include <avogadro/qtplugins/pluginmanager.h>
#include <avogadro/rendering/glrenderer.h>
#include <avogadro/rendering/scene.h>

#include <QtCore/QDateTime>
#include <QtCore/QDebug>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QMimeData>
#include <QtCore/QPointer>
#include <QtCore/QProcess>
#include <QtCore/QRandomGenerator>
#include <QtCore/QSettings>
#include <QtCore/QSortFilterProxyModel>
#include <QtCore/QStandardPaths>
#include <QtCore/QString>
#include <QtCore/QThread>
#include <QtCore/QTimer>
#include <QtCore/QUrl>
#include <QtCore/QVersionNumber>

#include <QtGui/QClipboard>
#include <QtGui/QCloseEvent>
#include <QtGui/QDesktopServices>
#include <QtGui/QKeyEvent>
#include <QtGui/QKeySequence>
#include <QtGui/QPainter>
#include <QtGui/QPalette>
#include <QtGui/QShortcut>
#include <QtGui/QUndoStack>

#include <QtNetwork/QNetworkAccessManager>
#include <QtNetwork/QNetworkReply>

#include <QActionGroup>
#include <QtWidgets/QAbstractSpinBox>
#include <QtWidgets/QApplication>
#include <QtWidgets/QColorDialog>
#include <QtWidgets/QDockWidget>
#include <QtWidgets/QFileDialog>
#include <QtWidgets/QHBoxLayout>
#include <QtWidgets/QHeaderView>
#include <QtWidgets/QInputDialog>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QMenu>
#include <QtWidgets/QMenuBar>
#include <QtWidgets/QMessageBox>
#include <QtWidgets/QPlainTextEdit>
#include <QtWidgets/QProgressDialog>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QStatusBar>
#include <QtWidgets/QTextEdit>
#include <QtWidgets/QToolBar>
#include <QtWidgets/QToolButton>
#include <QtWidgets/QTreeView>

#include <QScreen>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <limits>
#include <system_error>

#ifdef QTTESTING
#include <QXmlStreamReader>
#include <pqEventObserver.h>
#include <pqEventSource.h>
#include <pqTestUtility.h>
#endif

// RPC functionality is provided by the local rpc library
// The registerMoleQueue() function is currently disabled

namespace Avogadro {

namespace {

// Plugin commands that create or load a molecule, and so must run even when
// no molecule is active. Every other plugin command is refused up front with
// "No molecule" (see MainWindow::handleCommand()).
// TODO: replace with a flag on ExtensionPlugin::registerCommand() once
// avogadrolibs can say which commands work without a molecule.
bool commandCreatesMolecule(const QString& command)
{
  static const QStringList names = { QStringLiteral("fetchPDB"),
                                     QStringLiteral("fetchByName") };
  return names.contains(command, Qt::CaseInsensitive);
}

// Autosaves are gzip-compressed when this build can do it. The plain form is
// still recognized (and recovered, cleaned up) so that a change of build, or an
// older version's autosave, is never orphaned.
const QString autosaveBaseSuffix = QStringLiteral("_autosave.cjson");

QString autosaveSuffix()
{
  if (Io::compressionSupported(Io::Compression::Gzip))
    return autosaveBaseSuffix + QStringLiteral(".") +
           QString::fromStdString(
             Io::compressionExtension(Io::Compression::Gzip));
  return autosaveBaseSuffix;
}

QStringList autosaveNameFilters()
{
  return QStringList() << "*" + autosaveBaseSuffix
                       << "*" + autosaveBaseSuffix + ".gz";
}

// The name of the same autosave in the other (plain / gzip) form.
QString otherAutosaveForm(const QString& fileName)
{
  const QString gz = QStringLiteral(".gz");
  if (fileName.endsWith(gz))
    return fileName.left(fileName.size() - gz.size());
  return fileName + gz;
}

// Where autosaves live.
QString autosaveDirPath()
{
  return QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) +
         "/autosave";
}

// Dynamic property on a molecule holding the file name (no directory) of its
// autosave. It lives and dies with the QObject and, unlike Molecule::data(), is
// never serialized into a saved file.
const char* const autosaveProperty = "avogadroAutosaveFile";

// Dynamic property: the molecule was recovered from an autosave, so it has no
// saved copy and an empty undo stack. Its autosave is the only copy of the work
// and must survive undoing back to the empty stack.
const char* const recoveredProperty = "avogadroRecovered";

// Dynamic property: the dirty state of a molecule that is not the active one
// (the active molecule's state is MainWindow::m_moleculeDirty).
const char* const dirtyProperty = "avogadroDirty";

// The name an autosave is written under before it replaces the real one. It
// keeps the compression suffix (the format picks compression by suffix) but
// does not end in autosaveBaseSuffix (nor ".gz" of it), so it is never offered
// for recovery.
QString partialAutosaveName(const QString& autosaveName)
{
  const int pos = autosaveName.lastIndexOf(QStringLiteral("_autosave."));
  if (pos < 0)
    return QStringLiteral("partial-") + autosaveName;
  return autosaveName.left(pos) + QStringLiteral("_autosave-partial.") +
         autosaveName.mid(pos + 10);
}

// Whether a failed write to fileName may have damaged the molecule's own file.
// Opening a file for writing already empties it, so only a write to another
// file, or to one that cannot be opened, is known to be harmless.
bool mayHaveChangedFile(const QtGui::Molecule& molecule,
                        const QString& fileName)
{
  const QString own =
    QString::fromStdString(molecule.data("fileName").toString());
  if (own.isEmpty())
    return false;
  const QFileInfo target(fileName);
  if (QFileInfo(own) != target)
    return false;
  return !target.exists() || target.isWritable();
}

// True if the file is an autosave, i.e. in the autosave directory with an
// autosave name.
bool isAutosaveFile(const QString& path)
{
  const QFileInfo info(path);
  if (info.absoluteDir().canonicalPath() !=
      QDir(autosaveDirPath()).canonicalPath())
    return false;
  const QString name = info.fileName();
  return name.endsWith(autosaveBaseSuffix) ||
         name.endsWith(autosaveBaseSuffix + QStringLiteral(".gz"));
}

// Clean up a background read or write once its thread's finished() signal has
// arrived. The thread emits that just before it stops, so wait for it. The
// worker is deleted here because deleteLater() would never run: its thread has
// no event loop any more.
void deleteFileThread(QThread* thread, BackgroundFileFormat* worker)
{
  thread->wait();
  delete worker;
  thread->deleteLater();
}

// The chemical format is named by the extension underneath any compression
// suffix: "molecule.cjson.gz" is CJSON that happens to be gzipped, and
// Io::FileFormat recovers the codec from the same file name on its own.
QString chemicalSuffix(const QString& fileName)
{
  return QFileInfo(QString::fromStdString(
                     Io::stripCompressionSuffix(fileName.toStdString())))
    .suffix()
    .toLower();
}

// Add @a extension ahead of any compression suffix, so that supplying a
// default for "molecule.gz" yields "molecule.cjson.gz" rather than the
// unreadable "molecule.gz.cjson".
QString withChemicalExtension(const QString& fileName, const QString& extension)
{
  const std::string name = fileName.toStdString();
  const std::string stripped = Io::stripCompressionSuffix(name);
  return QString::fromStdString(stripped + "." + extension.toStdString() +
                                name.substr(stripped.size()));
}

// True if @p value is a JSON number holding a whole number that fits in an
// int, writing it to @p out. Used to validate script-supplied indices, so it
// is strict about both halves: a string such as "0" or a boolean is not a
// number (QVariant would convert them), QVariant::toInt() rounds a fractional
// double in Qt 6 (which would silently accept something like 2.5), and casting
// an out-of-range double to int is undefined behavior, which a huge value like
// 1e20 would otherwise reach.
bool wholeNumber(const QVariant& value, int* out)
{
  switch (value.metaType().id()) {
    case QMetaType::Double:
    case QMetaType::Float:
    case QMetaType::Int:
    case QMetaType::UInt:
    case QMetaType::LongLong:
    case QMetaType::ULongLong:
      break;
    default:
      return false;
  }

  bool ok = false;
  const double asDouble = value.toDouble(&ok);
  if (!ok || !std::isfinite(asDouble) || asDouble != std::floor(asDouble))
    return false;
  if (asDouble < static_cast<double>(std::numeric_limits<int>::min()) ||
      asDouble > static_cast<double>(std::numeric_limits<int>::max()))
    return false;
  *out = static_cast<int>(asDouble);
  return true;
}

// Why an index option was refused. The callers word the message themselves:
// the layer verbs' messages are translated, the molecule verbs' are not.
enum class IndexStatus
{
  Valid,
  Missing,
  NotWholeNumber,
  OutOfRange
};

// Read the script-supplied index @p key from @p options, which must name one of
// @p count items. @p out receives the number as soon as it is a whole number,
// in range or not, so that an out-of-range message can quote it.
IndexStatus indexFromOptions(const QVariantMap& options, const QString& key,
                             int count, int* out)
{
  if (!options.contains(key))
    return IndexStatus::Missing;
  if (!wholeNumber(options.value(key), out))
    return IndexStatus::NotWholeNumber;
  if (*out < 0 || *out >= count)
    return IndexStatus::OutOfRange;
  return IndexStatus::Valid;
}

// The message for a molecule index that was refused.
QString moleculeIndexMessage(IndexStatus status, int index, int count)
{
  switch (status) {
    case IndexStatus::Missing:
      return MainWindow::tr("Missing 'index' parameter.");
    case IndexStatus::NotWholeNumber:
      return MainWindow::tr("'index' must be a whole number.");
    case IndexStatus::OutOfRange:
      return MainWindow::tr("'index' %1 is out of range (%2 molecules are "
                            "open).")
        .arg(index)
        .arg(count);
    case IndexStatus::Valid:
      break;
  }
  return QString();
}

} // namespace

#ifdef QTTESTING
class XMLEventObserver : public pqEventObserver
{
  QXmlStreamWriter* XMLStream;
  QString XMLString;

public:
  XMLEventObserver(QObject* p) : pqEventObserver(p)
  {
    this->XMLStream = nullptr;
  }
  ~XMLEventObserver()
  {
    if (this->XMLStream) {
      this->XMLStream->writeEndElement(); // close properly
      this->XMLStream->writeEndDocument();
      delete this->XMLStream;
      this->XMLStream = nullptr;
    }

    // Flush any remaining content to the stream
    if (this->Stream && !this->XMLString.isEmpty()) {
      *this->Stream << this->XMLString;
      this->Stream->flush(); // Ensure it's written
    }
  }

protected:
  virtual void setStream(QTextStream* stream) override
  {
    if (this->XMLStream) {
      this->XMLStream->writeEndElement();
      this->XMLStream->writeEndDocument();
      delete this->XMLStream;
      this->XMLStream = nullptr;
    }
    if (this->Stream) {
      *this->Stream << this->XMLString;
      this->Stream->flush(); // make sure to flush
    }

    this->XMLString = QString();
    pqEventObserver::setStream(stream);
    if (this->Stream) {
      this->XMLStream = new QXmlStreamWriter(&this->XMLString);
      this->XMLStream->setAutoFormatting(true);
      this->XMLStream->writeStartDocument();
      this->XMLStream->writeStartElement("events");
    }
  }

  virtual void onRecordEvent(const QString& widget, const QString& command,
                             const QString& arguments,
                             const int& eventType = 0) override
  {
    if (this->XMLStream) {
      this->XMLStream->writeStartElement("event");
      this->XMLStream->writeAttribute("widget", widget);
      this->XMLStream->writeAttribute("command", command);
      this->XMLStream->writeAttribute("arguments", arguments);
      this->XMLStream->writeAttribute("eventType", QString::number(eventType));
      this->XMLStream->writeEndElement();
    }
  }
};

class XMLEventSource : public pqEventSource
{
  typedef pqEventSource Superclass;
  QXmlStreamReader* XMLStream;

public:
  XMLEventSource(QObject* p) : Superclass(p) { this->XMLStream = nullptr; }
  ~XMLEventSource() { delete this->XMLStream; }

protected:
  virtual void setContent(const QString& xmlfilename) override
  {
    delete this->XMLStream;
    this->XMLStream = nullptr;

    QFile xml(xmlfilename);
    if (!xml.open(QIODevice::ReadOnly)) {
      qDebug() << "Failed to load " << xmlfilename;
      return;
    }
    QByteArray data = xml.readAll();
    this->XMLStream = new QXmlStreamReader(data);
  }

  int getNextEvent(QString& widget, QString& command, QString& arguments,
                   int& eventType) override
  {
    if (this->XMLStream->atEnd())
      return DONE;
    while (!this->XMLStream->atEnd()) {
      QXmlStreamReader::TokenType token = this->XMLStream->readNext();
      if (token == QXmlStreamReader::StartElement) {
        if (this->XMLStream->name() == "event")
          break;
      }
    }
    if (this->XMLStream->atEnd())
      return DONE;

    widget = this->XMLStream->attributes().value("widget").toString();
    command = this->XMLStream->attributes().value("command").toString();
    arguments = this->XMLStream->attributes().value("arguments").toString();
    eventType =
      this->XMLStream->attributes().value("eventType").toString().toInt();
    return SUCCESS;
  }
};
#endif

using Io::FileFormat;
using Io::FileFormatManager;
using QtGui::CustomElementDialog;
using QtGui::ExtensionPlugin;
using QtGui::ExtensionPluginFactory;
using QtGui::FileFormatDialog;
using QtGui::Molecule;
using QtGui::MultiViewWidget;
using QtGui::RWMolecule;
using QtGui::ScenePlugin;
using QtGui::ScenePluginFactory;
using QtGui::ScenePluginModel;
using QtGui::ToolPlugin;
using QtGui::ToolPluginFactory;
using QtGui::Utilities::dialogsSkipped;
using QtOpenGL::ActiveObjects;
using QtOpenGL::GLWidget;
using QtPlugins::PluginManager;
using std::string;
using std::vector;

MainWindow::MainWindow(const QStringList& fileNames, bool disableSettings,
                       bool skipAutosave, bool skipDialogs)
  : m_molecule(nullptr), m_rwMolecule(nullptr), m_moleculeModel(nullptr),
    m_layerModel(nullptr), m_activeScenePlugin(nullptr),
    m_menuBuilder(new MenuBuilder), m_fileReadThread(nullptr),
    m_fileWriteThread(nullptr), m_threadedReader(nullptr),
    m_threadedWriter(nullptr), m_readProgressDialog(nullptr),
    m_writeProgressDialog(nullptr), m_fileReadMolecule(nullptr),
    m_fileToolBar(new QToolBar(this)), m_toolToolBar(new QToolBar(this)),
    m_moleculeDirty(false), m_undo(nullptr), m_redo(nullptr),
    m_copyImage(nullptr), m_viewFactory(new ViewFactory)
#ifdef _3DCONNEXION
    ,
    m_TDxController(nullptr)
#endif
{
  // Route the reserved camera-navigation shortcut (Ctrl/Cmd+arrow) to the
  // GL widget even when keyboard focus is elsewhere (docks, tool settings,
  // layer view).
  qApp->installEventFilter(this);

  // Plugins check this to avoid modal prompts in scripted runs, and they load
  // and receive molecules during this constructor: set it before anything else.
  if (skipDialogs)
    QtGui::Utilities::setDialogsSkipped(true);

  // If disable settings, ensure we create a cleared QSettings object.
  if (disableSettings) {
    QSettings settings;
    settings.clear();
    settings.sync();
  }
  // The default settings will be used if everything was cleared.
  readSettings();

  // check for auto-save files
  m_skipAutosave = skipAutosave;
  if (dialogsSkipped()) {
    qInfo("--skip-dialogs: skipped autosave recovery check; autosave files "
          "left untouched.");
  } else if (!m_skipAutosave) {
    checkAutosaveRecovery();
  }

  // check for version update
  checkUpdate();

#ifdef QTTESTING
  // Set up QtTesting before constructing any widgets so startup and plugin
  // UI can participate in record/playback.
  m_testUtility = new pqTestUtility(this);
  m_testUtility->addEventObserver("xml", new XMLEventObserver(this));
  m_testUtility->addEventSource("xml", new XMLEventSource(this));
#endif

  // Created before the plugins load so buildTools() and the extension loop
  // below can register with it.
  m_targets = new TargetRegistry(this);
  m_targets->setToolBar(m_toolToolBar);

  // Now load the plugins.
  PluginManager* plugin = PluginManager::instance();
  plugin->load();

  // Call this a second time, not needed but ensures plugins only load once.
  plugin->load();

  QList<ExtensionPluginFactory*> extensions =
    plugin->pluginFactories<ExtensionPluginFactory>();
#ifndef NDEBUG
  qDebug() << "Extension plugins dynamically found…" << extensions.size();
#endif
  foreach (ExtensionPluginFactory* factory, extensions) {
    ExtensionPlugin* extension =
      factory->createInstance(QCoreApplication::instance());
    if (extension) {
#ifdef Q_OS_WIN
      qDebug() << " loading extension plugin: " << extension->name();
#endif
      extension->setParent(this);
      connect(this, &MainWindow::moleculeChanged, extension,
              &QtGui::ExtensionPlugin::setMolecule);
      connect(extension, &QtGui::ExtensionPlugin::moleculeReady, this,
              &MainWindow::moleculeReady);
      connect(extension, &QtGui::ExtensionPlugin::fileFormatsReady, this,
              &MainWindow::fileFormatsReady);
      connect(extension, &QtGui::ExtensionPlugin::requestActiveTool, this,
              &MainWindow::setActiveTool);
      connect(extension, &QtGui::ExtensionPlugin::requestActiveDisplayTypes,
              this, &MainWindow::setActiveDisplayTypes);
      connect(extension, &QtGui::ExtensionPlugin::registerCommand, this,
              &MainWindow::registerExtensionCommand);
      connect(extension, &QtGui::ExtensionPlugin::actionsChanged, this,
              [this, extension]() {
                buildMenu(extension);
                if (m_initialized) {
                  m_menuBuilder->buildMenuBar(menuBar());
                  // The menus were replaced; tell the extensions again.
                  m_targets->menusRebuilt();
                }
              });
      // Connects the highlight signals by name; harmless for an extension
      // (or an avogadrolibs) that does not have them.
      m_targets->addExtension(extension);
      extension->registerCommands();
      m_extensions.append(extension);
    }
  }

  // Clean the pixi cache if it's been more than 30 days
  QSettings settings;
  QDateTime lastCleaned = settings.value("pixi/lastCacheClean").toDateTime();
  QDateTime now = QDateTime::currentDateTime();
  if (!lastCleaned.isValid() || lastCleaned.daysTo(now) > 30) {
#ifdef Q_OS_WIN
    QString pixiPath =
      QtGui::Utilities::findExecutablePath(QStringLiteral("pixi.exe"));
#else
    QString pixiPath =
      QtGui::Utilities::findExecutablePath(QStringLiteral("pixi"));
#endif
    if (!pixiPath.isEmpty()) {
      QProcess::startDetached(pixiPath, QStringList() << "clean"
                                                      << "cache"
                                                      << "-y");
      settings.setValue("pixi/lastCacheClean", now);
    }
  }

  // Scan for pyproject.toml-based plugin packages.
  loadPackages();

  // now we can build the menus for extensions
  foreach (ExtensionPlugin* extension, m_extensions) {
    buildMenu(extension);
  }

  // Now set up the interface.
#ifdef Q_OS_WIN
  qDebug() << " setting interface ";
#endif
  setupInterface();

  // Build up the standard menus, incorporate dynamic menus.
#ifdef Q_OS_WIN
  qDebug() << " building menu ";
#endif
  buildMenu();
  m_initialized = true;
  // Everything is registered; send the first target map.
  m_targets->start();
#ifdef Q_OS_WIN
  qDebug() << " updating recent files ";
#endif
  updateRecentFiles();

  // Open Babel registers its file formats only when its format query returns
  // (see fileFormatsReady()). Stop waiting for them after a while, so that a
  // missing or broken Open Babel does not hold up file requests for good.
  QTimer::singleShot(10000, this, &MainWindow::settlePluginFormats);

  // The file(s) passed in may need a plugin's format, so they are opened when
  // the formats have settled.
  if (!fileNames.isEmpty()) {
    m_queuedFiles = fileNames;
  } else {
#ifdef Q_OS_WIN
    qDebug() << " creating new molecule ";
#endif
    newMolecule();
  }

#ifdef Avogadro_ENABLE_RPC
  // Wait a few seconds to attempt registering with MoleQueue.
  QTimer::singleShot(3000, this, &MainWindow::registerMoleQueue);
#endif // Avogadro_ENABLE_RPC

  statusBar()->showMessage(tr("Ready…"), 2000);

  updateWindowTitle();

  // Add non-action shortcuts
#ifdef Q_OS_MAC
  auto* nextShortcut = new QShortcut(QKeySequence("Meta+Tab"), this);
#else
  auto* nextShortcut = new QShortcut(QKeySequence("Ctrl+Tab"), this);
#endif
  connect(nextShortcut, &QShortcut::activated, this, &MainWindow::nextMolecule);

  // QKeySequence::PreviousChild not working for some reason
#ifdef Q_OS_MAC
  auto* prevShortcut = new QShortcut(QKeySequence("Meta+Shift+Tab"), this);
#else
  auto* prevShortcut = new QShortcut(QKeySequence("Ctrl+Shift+Tab"), this);
#endif
  connect(prevShortcut, &QShortcut::activated, this,
          &MainWindow::previousMolecule);

  // Cycle keyboard focus between the 3D view and the visible docked panes
  auto* nextPaneShortcut = new QShortcut(QKeySequence("F6"), this);
  connect(nextPaneShortcut, &QShortcut::activated, this,
          &MainWindow::focusNextPane);

  auto* prevPaneShortcut = new QShortcut(QKeySequence("Shift+F6"), this);
  connect(prevPaneShortcut, &QShortcut::activated, this,
          &MainWindow::focusPreviousPane);

#ifdef _3DCONNEXION
  GLWidget* glWidget =
    qobject_cast<GLWidget*>(m_multiViewWidget->activeWidget());

  m_TDxController = new TDxController(this, glWidget);

  connect(this, &MainWindow::moleculeChanged, m_TDxController,
          &TDxController::updateMolecule);

  m_TDxController->enableController();

  QMap<QString, QList<QAction*>> actionsMap = m_menuBuilder->getMenuActions();
  QList<QAction*> toolActions;

  for (auto tool : m_tools)
    toolActions.push_back(tool->activateAction());

  actionsMap.insert("Toolbox", toolActions);

  m_TDxController->exportCommands(actionsMap);
#endif
}

MainWindow::~MainWindow()
{
  // Do this first, while our members are still alive: the views, and the
  // plugins parented to them, are deleted later by QWidget::~QWidget.
  disconnectCommandSignals();

  // A file that is still being read or saved: let it finish, as the threads
  // must not be running when they are deleted with this window.
  if (m_fileReadThread != nullptr)
    deleteFileThread(m_fileReadThread, m_threadedReader);
  if (m_fileWriteThread != nullptr)
    deleteFileThread(m_fileWriteThread, m_threadedWriter);

#ifdef _3DCONNEXION
  m_TDxController->disableController();
#endif
  writeSettings();
  delete m_molecule;
  delete m_menuBuilder;
  delete m_viewFactory;
}

void MainWindow::setupInterface()
{
  // We take care of setting up the main interface here, along with any custom
  // pieces that might be added for saved settings etc.
  setAcceptDrops(true); // allow drag-and-drop of files

  connect(qApp, &QGuiApplication::screenRemoved, this,
          [this](QScreen*) { ensureWindowOnScreen(); });

  QSettings settings;

  m_multiViewWidget = new QtGui::MultiViewWidget(this);
  m_multiViewWidget->setFactory(m_viewFactory);
  setCentralWidget(m_multiViewWidget);
  auto* glWidget = new GLWidget(this);
  m_viewFactory->setGLWidget(glWidget);

  // set the background color (alpha channel default should be opaque)
  auto color =
    settings.value("backgroundColor", QColor(0, 0, 0, 255)).value<QColor>();
  Vector4ub cColor;
  cColor[0] = static_cast<unsigned char>(color.red());
  cColor[1] = static_cast<unsigned char>(color.green());
  cColor[2] = static_cast<unsigned char>(color.blue());
  cColor[3] = static_cast<unsigned char>(color.alpha());

  Avogadro::Rendering::Scene* scene = &glWidget->renderer().scene();
  scene->setBackgroundColor(cColor);

  m_multiViewWidget->addWidget(glWidget);
  ActiveObjects::instance().setActiveGLWidget(glWidget);

  // set solid pipeline parameters
  Rendering::SolidPipeline* pipeline = &glWidget->renderer().solidPipeline();
  if (pipeline) {
    pipeline->setAoEnabled(
      settings.value("MainWindow/ao_enabled", false).toBool());
    pipeline->setDofEnabled(
      settings.value("MainWindow/dof_enabled", false).toBool());
    pipeline->setFogEnabled(
      settings.value("MainWindow/fog_enabled", true).toBool());
    pipeline->setAoStrength(
      settings.value("MainWindow/ao_strength", 1.0f).toFloat());
    pipeline->setEdEnabled(
      settings.value("MainWindow/ed_enabled", false).toBool());
    pipeline->setEdStrength(
      settings.value("MainWindow/ed_strength", 1.0f).toFloat());

    // set background color
    pipeline->setBackgroundColor(cColor);
  }

  // Our tool dock.
  m_toolDock = new QDockWidget(tr("Tool"), this);
  // The Editor targets are only visible while this dock shows its widget.
  m_targets->setToolDock(m_toolDock);
  addDockWidget(Qt::LeftDockWidgetArea, m_toolDock);

  // Our dock for toggling different display types.
  m_sceneDock = new QDockWidget(tr("Display Types"), this);
  m_sceneTreeView = new QTreeView(m_sceneDock);
  m_sceneTreeView->setIndentation(0);
  m_sceneTreeView->setSelectionBehavior(QAbstractItemView::SelectRows);
  m_sceneTreeView->setSelectionMode(QAbstractItemView::SingleSelection);
  m_sceneTreeView->setSortingEnabled(true);
  m_sceneDock->setWidget(m_sceneTreeView);
  addDockWidget(Qt::LeftDockWidgetArea, m_sceneDock);

  // Our dock for configuring the display types.
  m_viewDock = new QDockWidget(tr("Display Type Settings"), this);
  addDockWidget(Qt::LeftDockWidgetArea, m_viewDock);

  // Our molecule dock.
  m_moleculeDock = new QDockWidget(tr("Files"), this);
  m_moleculeTreeView = new QTreeView(m_moleculeDock);
  m_moleculeTreeView->setIndentation(0);
  m_moleculeTreeView->setItemDelegateForColumn(
    0, new QtGui::RichTextDelegate(m_moleculeTreeView));
  m_moleculeTreeView->setSelectionBehavior(QAbstractItemView::SelectRows);
  m_moleculeTreeView->setSelectionMode(QAbstractItemView::SingleSelection);
  m_moleculeDock->setWidget(m_moleculeTreeView);
  addDockWidget(Qt::LeftDockWidgetArea, m_moleculeDock);

  // Our layer dock.
  m_layerDock = new QDockWidget(tr("Layers"), this);
  m_layerTreeView = new QTreeView(m_layerDock);
  m_layerTreeView->setIndentation(0);
  m_layerTreeView->setSelectionBehavior(QAbstractItemView::SelectRows);
  m_layerTreeView->setSelectionMode(QAbstractItemView::SingleSelection);
  m_layerDock->setWidget(m_layerTreeView);
  addDockWidget(Qt::LeftDockWidgetArea, m_layerDock);

  // this doesn't seem necessary
  //  m_layerDock->setVisible(settings.value("layerDock", true).toBool());

  tabifyDockWidget(m_moleculeDock, m_layerDock);
  m_moleculeDock->raise();

  // Switch to our fallback icons if there are no platform-specific icons.
  if (!QIcon::hasThemeIcon("document-new")) {
#if QT_VERSION >= QT_VERSION_CHECK(6, 7, 0)
    QIcon::setFallbackThemeName("fallback");
#else
    QIcon::setThemeName("fallback");
#endif
  }

  QIcon icon(":/icons/avogadro.png");
  setWindowIcon(icon);

#ifndef Q_OS_MAC
  m_fileToolBar->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
  m_fileToolBar->setWindowTitle(tr("File", "File toolbar"));
  addToolBar(m_fileToolBar);
#else
  m_fileToolBar->hide();
#endif
  m_toolToolBar->setWindowTitle(tr("Tools", "Tools toolbar"));
  addToolBar(m_toolToolBar);

  // Create the scene plugin model
  m_sceneTreeView->setAlternatingRowColors(true);
  m_sceneTreeView->header()->setStretchLastSection(false);
  m_sceneTreeView->header()->setVisible(false);
  if (m_sceneTreeView->header()->count() > 0)
    m_sceneTreeView->header()->setSectionResizeMode(0, QHeaderView::Stretch);
  connect(m_sceneTreeView, &QAbstractItemView::activated, this,
          &MainWindow::sceneItemActivated);
  connect(m_sceneTreeView, &QAbstractItemView::clicked, this,
          &MainWindow::sceneItemActivated);

  // Create the molecule model
  m_moleculeModel = new QtGui::MoleculeModel(this);
  m_moleculeTreeView->setModel(m_moleculeModel);
  m_moleculeTreeView->setSelectionBehavior(QAbstractItemView::SelectRows);
  m_moleculeTreeView->setAlternatingRowColors(true);
  m_moleculeTreeView->header()->setStretchLastSection(false);
  m_moleculeTreeView->header()->setVisible(false);
  m_moleculeTreeView->header()->setSectionResizeMode(0, QHeaderView::Stretch);
  m_moleculeTreeView->header()->setSectionResizeMode(1, QHeaderView::Fixed);
  m_moleculeTreeView->header()->resizeSection(1, 30);
  connect(m_moleculeTreeView, &QAbstractItemView::activated, this,
          &MainWindow::moleculeActivated);
  connect(m_moleculeTreeView, &QAbstractItemView::clicked, this,
          &MainWindow::moleculeActivated);

  m_layerModel = new QtGui::LayerModel(this);
  m_layerTreeView->setModel(m_layerModel);
  m_layerTreeView->setSelectionBehavior(QAbstractItemView::SelectRows);
  m_layerTreeView->setAlternatingRowColors(true);
  m_layerTreeView->header()->setStretchLastSection(false);
  m_layerTreeView->header()->setVisible(false);
  m_layerTreeView->header()->setSectionResizeMode(0, QHeaderView::Stretch);
  for (int i = 1; i < m_layerModel->columnCount(QModelIndex()); ++i) {
    m_layerTreeView->header()->setSectionResizeMode(i, QHeaderView::Fixed);
    m_layerTreeView->header()->resizeSection(i, 25);
  }
  connect(m_layerTreeView, &QAbstractItemView::activated, this,
          &MainWindow::layerActivated);
  connect(m_layerTreeView, &QAbstractItemView::clicked, this,
          &MainWindow::layerActivated);
  connect(m_sceneTreeView, &QAbstractItemView::clicked, m_layerModel,
          &QtGui::LayerModel::updateRows);

  viewActivated(glWidget);
  buildTools();
  CrashReporter::attachSessionContext(glWidget);
  // Connect to the invalid context signal, check whether GL is initialized.
  // connect(m_glWidget, SIGNAL(rendererInvalid()), SLOT(rendererInvalid()));
  connect(m_multiViewWidget, &QtGui::MultiViewWidget::activeWidgetChanged, this,
          &MainWindow::viewActivated);

  setupExtensionDocks();
}

void MainWindow::setupExtensionDocks()
{
  foreach (QtGui::ExtensionPlugin* extension, m_extensions) {
    foreach (QDockWidget* dock, extension->dockWidgets()) {
      if (dock == nullptr)
        continue;

      addDockWidget(extension->preferredDockArea(dock), dock);

      // Contributed docks start hidden -- the window already carries five of
      // its own. The plugin shows its dock from its own menu action, which is
      // also where it decides where that action lives.
      dock->hide();
    }
  }
}

void MainWindow::closeActiveMolecule()
{
  if (!saveFileIfNeeded()) {
    return;
  }

  closeMolecule(m_molecule);
}

void MainWindow::closeMolecule(Molecule* molecule)
{
  if (molecule == nullptr)
    return;

  const QList<Molecule*> molecules = m_moleculeModel->molecules();
  const int idx = molecules.indexOf(molecule);

  if (idx < 0)
    return;

  // Closing a molecule that is not the active one leaves the active one alone.
  if (molecule == m_molecule) {
    if (idx == 0) {
      // if the current molecule is the first one in the list, and it is not
      // the only one we make the next molecule the starting one
      if (molecules.size() > 1) {
        setMolecule(molecules[idx + 1]);
      } else {
        // the last molecule: there must always be one open
        newMolecule();
      }
    }
    // otherwise we just set the current molecule to the one before
    else {
      setMolecule(molecules[idx - 1]);
    }
  }

  removeAutosave(molecule);
  m_moleculeModel->removeItem(molecule);
}

bool MainWindow::isModified(const Molecule* molecule) const
{
  if (molecule == nullptr)
    return false;
  // Dirty state travels with a molecule while it is not the active one (see
  // setMolecule()).
  if (molecule == m_molecule)
    return m_moleculeDirty;
  return molecule->property(dirtyProperty).toBool();
}

void MainWindow::warnUser(Severity severity, const QString& title,
                          const QString& text)
{
  if (dialogsSkipped()) {
    QString oneLine = text;
    oneLine.replace(QLatin1Char('\n'), QLatin1Char(' '));
    qWarning("--skip-dialogs: skipped '%s' dialog; %s", qPrintable(title),
             qPrintable(oneLine));
    return;
  }

  switch (severity) {
    case Severity::Information:
      QMessageBox::information(this, title, text);
      break;
    case Severity::Warning:
      QMessageBox::warning(this, title, text);
      break;
    case Severity::Critical:
      QMessageBox::critical(this, title, text);
      break;
  }
}

QVariantList MainWindow::moleculeSummaries() const
{
  QVariantList summaries;
  const QList<Molecule*> molecules = m_moleculeModel->molecules();
  for (int i = 0; i < molecules.size(); ++i) {
    const Molecule* mol = molecules[i];
    QVariantMap entry;
    entry["index"] = i;
    entry["active"] = mol == m_molecule;
    entry["atomCount"] = static_cast<qulonglong>(mol->atomCount());
    entry["formula"] = QString::fromStdString(mol->formula());
    entry["fileName"] =
      QString::fromStdString(mol->data("fileName").toString());
    entry["modified"] = isModified(mol);
    summaries.append(entry);
  }
  return summaries;
}

QVariantList MainWindow::toolSummaries() const
{
  QVariantList tools;
  const GLWidget* glWidget = activeGLWidget();
  if (glWidget == nullptr)
    return tools;

  const ToolPlugin* active = glWidget->activeTool();
  const QList<ToolPlugin*> plugins = glWidget->tools();
  for (const ToolPlugin* plugin : plugins) {
    if (plugin == nullptr)
      continue;
    QVariantMap entry;
    entry["name"] = plugin->objectName();
    entry["displayName"] = plugin->name();
    entry["active"] = plugin == active;
    tools.append(entry);
  }
  return tools;
}

QVariantMap MainWindow::moleculePosition() const
{
  const QList<Molecule*> molecules = m_moleculeModel->molecules();
  QVariantMap position;
  position["index"] = static_cast<int>(molecules.indexOf(m_molecule));
  position["count"] = static_cast<int>(molecules.size());
  return position;
}

bool MainWindow::canUndo() const
{
  return m_molecule != nullptr && m_molecule->undoMolecule() != nullptr &&
         m_molecule->undoMolecule()->undoStack().canUndo();
}

bool MainWindow::canRedo() const
{
  return m_molecule != nullptr && m_molecule->undoMolecule() != nullptr &&
         m_molecule->undoMolecule()->undoStack().canRedo();
}

QVariantMap MainWindow::undoState() const
{
  QVariantMap state;
  QString undoText, redoText;
  if (m_molecule != nullptr && m_molecule->undoMolecule() != nullptr) {
    const QUndoStack& stack = m_molecule->undoMolecule()->undoStack();
    undoText = stack.undoText();
    redoText = stack.redoText();
  }
  state["canUndo"] = canUndo();
  state["canRedo"] = canRedo();
  state["undoText"] = undoText;
  state["redoText"] = redoText;
  state["modified"] = m_moleculeDirty;
  return state;
}

namespace {

// Ctrl (Command on macOS) + arrow keys always drive the camera. Ctrl+Shift is
// excluded: it belongs to the manipulator tool.
bool isNavigationShortcut(const QKeyEvent* e)
{
  if (!(e->modifiers() & Qt::ControlModifier) ||
      (e->modifiers() & Qt::ShiftModifier))
    return false;

  switch (e->key()) {
    case Qt::Key_Left:
    case Qt::Key_Right:
    case Qt::Key_Up:
    case Qt::Key_Down:
      return true;
    default:
      return false;
  }
}

// Never steal the sequence from something the user is typing in.
bool isTextEntry(const QWidget* widget)
{
  return qobject_cast<const QLineEdit*>(widget) != nullptr ||
         qobject_cast<const QAbstractSpinBox*>(widget) != nullptr ||
         qobject_cast<const QTextEdit*>(widget) != nullptr ||
         qobject_cast<const QPlainTextEdit*>(widget) != nullptr;
}

} // namespace

bool MainWindow::eventFilter(QObject* watched, QEvent* event)
{
  const QEvent::Type type = event->type();
  if (type != QEvent::KeyPress && type != QEvent::ShortcutOverride)
    return QMainWindow::eventFilter(watched, event);

  auto* keyEvent = static_cast<QKeyEvent*>(event);
  if (!isNavigationShortcut(keyEvent))
    return QMainWindow::eventFilter(watched, event);

  QWidget* focus = QApplication::focusWidget();
  if (focus == nullptr || focus->window() != this || isTextEntry(focus))
    return QMainWindow::eventFilter(watched, event);

  GLWidget* glWidget = ActiveObjects::instance().activeGLWidget();
  // watched == glWidget covers both "the view already has focus" (deliver
  // normally) and the re-entrant pass from the sendEvent() below, which would
  // otherwise recurse forever.
  if (glWidget == nullptr || watched == glWidget)
    return QMainWindow::eventFilter(watched, event);

  // Claim the sequence before QShortcutMap can consume it; the matching key
  // press arrives on the next pass.
  if (type == QEvent::ShortcutOverride) {
    event->accept();
    return true;
  }

  QKeyEvent forwarded(QEvent::KeyPress, keyEvent->key(), keyEvent->modifiers(),
                      keyEvent->text(), keyEvent->isAutoRepeat(),
                      static_cast<ushort>(keyEvent->count()));
  forwarded.ignore();
  QApplication::sendEvent(glWidget, &forwarded);
  return forwarded.isAccepted();
}

void MainWindow::closeEvent(QCloseEvent* e)
{
  // Wait for a running save: it decides whether there are unsaved changes, and
  // it may fail. backgroundWriterFinished() closes the window.
  if (m_fileWriteThread != nullptr) {
    m_closeAfterSave = true;
    e->ignore();
    return;
  }

  writeSettings();
  if (!saveFileIfNeeded()) {
    e->ignore();
    return;
  }
  // Quitting: the active document was saved or discarded (or was clean).
  // Other open documents keep their autosaves for recovery.
  removeAutosave(m_molecule);
  QMainWindow::closeEvent(e);
}

void MainWindow::changeEvent(QEvent* e)
{
  // it's supposed to be through a theme change
  // but on macOS, it seems to be triggered
  // by a palette change, so we handle both
  if (e->type() == QEvent::ApplicationPaletteChange ||
      e->type() == QEvent::PaletteChange || e->type() == QEvent::ThemeChange) {
    e->accept();

    const bool darkMode = QtGui::colorTheme() == QtGui::ColorTheme::Dark;

    // Handle theme changes by telling tools to update their icons.
    for (ToolPlugin* tool : m_tools) {
      if (tool != nullptr)
        tool->setIcon(darkMode);
    }

    // change the theme of the molecule model
    if (m_moleculeModel != nullptr)
      m_moleculeModel->loadIcons(darkMode);
  }

  QMainWindow::changeEvent(e);
}

void MainWindow::dragEnterEvent(QDragEnterEvent* event)
{
  if (event->mimeData()->hasUrls())
    event->acceptProposedAction();
  else
    event->ignore();
}

void MainWindow::dropEvent(QDropEvent* event)
{
  if (event->mimeData()->hasUrls()) {
    // TODO: check for ZIP, TAR, PY scripts (plugins)
    foreach (const QUrl& url, event->mimeData()->urls()) {
      if (url.isLocalFile()) {
        QString fileName = url.toLocalFile();
        QFileInfo info(fileName);
        QString extension = info.completeSuffix(); // e.g. .tar.gz or .pdb.gz

        // add these to m_queuedFiles
        // so we can read them later
        m_queuedFiles.append(fileName);
      }
    }
    if (!m_queuedFiles.empty())
      readQueuedFiles();

    event->acceptProposedAction();
  } else
    event->ignore();
}

void MainWindow::moleculeReady(int)
{
  auto* extension = qobject_cast<ExtensionPlugin*>(sender());
  if (extension) {
    auto* mol = new Molecule(this);
    if (extension->readMolecule(*mol))
      setOpenedMolecule(mol);
  }
}

void MainWindow::newMolecule()
{
  setMolecule(new Molecule(this));
}

template <class T, class M>
void setWidgetMolecule(T* glWidget, M* mol)
{
  // reset the camera when the previous molecule was empty
  M* previousMol = glWidget->molecule();
  bool needReset = (previousMol == nullptr || previousMol->atomCount() == 0);
  glWidget->setMolecule(mol);
  glWidget->updateScene();
  if (needReset) {
    glWidget->resetCamera();
  }
}

void setDefaultViews(MultiViewWidget* viewWidget)
{
  QSettings settings;
  // save the enabled scene / render plugins
  if (auto* glWidget = qobject_cast<GLWidget*>(viewWidget->activeWidget())) {

    const ScenePluginModel* sceneModel = &glWidget->sceneModel();
    bool anyPluginTrue = false;
    // load plugins normally, if all non-ignore are false.
    // restore the default behavior
    for (ScenePlugin* plugin : sceneModel->scenePlugins()) {
      QString settingsKey("MainWindow/" + plugin->objectName());
      auto behavior = plugin->defaultBehavior();
      // with no saved value (e.g., a newly added plugin), use the default
      bool fallback = plugin->isEnabled();
      if (behavior != ScenePlugin::DefaultBehavior::Ignore)
        fallback = (behavior == ScenePlugin::DefaultBehavior::True);
      bool enabled = settings.value(settingsKey, fallback).toBool();
      if (behavior != ScenePlugin::DefaultBehavior::Ignore && enabled) {
        anyPluginTrue = true;
      }
      plugin->setEnabled(enabled);
    }
    if (!anyPluginTrue) {
      for (auto plugin : sceneModel->scenePlugins()) {
        QString settingsKey("MainWindow/" + plugin->objectName());
        auto behavior = plugin->defaultBehavior();
        if (behavior != ScenePlugin::DefaultBehavior::Ignore) {
          plugin->setEnabled(behavior == ScenePlugin::DefaultBehavior::True);
          settings.setValue(settingsKey, plugin->isEnabled());
        }
      }
    }
  }
}
void MainWindow::setMolecule(Molecule* mol)
{
  if (!mol)
    return;

  // Selecting the molecule that is already active changes nothing, so stop
  // here. Running on would sever the connection below that marks the molecule
  // modified (later edits would never ask to be saved), in two ways: this
  // function disconnects the old molecule, and GLWidget::setMolecule() in
  // avogadrolibs disconnects every connection of the molecule it already shows.
  // The first is also handled below; the second is being fixed in avogadrolibs,
  // and until then this return is what protects the connection.
  if (mol == m_molecule && m_moleculeModel->molecules().contains(mol))
    return;
  // Set the new molecule, ensure both molecules are in the model.
  if (m_molecule && !m_moleculeModel->molecules().contains(m_molecule)) {
    m_moleculeModel->addItem(m_molecule);
  }
  if (!m_moleculeModel->molecules().contains(mol)) {
    m_moleculeModel->addItem(mol);
  }

  Molecule* oldMolecule(m_molecule);
  // Dirty state travels with the molecule while it is not the active one.
  if (oldMolecule && oldMolecule != mol)
    oldMolecule->setProperty(dirtyProperty, m_moleculeDirty);
  m_molecule = mol;

  // If the molecule is empty, make the editor active. Otherwise, use the
  // navigator tool.
  if (m_molecule) {
    QString targetToolName =
      m_molecule->atomCount() > 0 ? "Navigator" : "Editor";
    setActiveTool(targetToolName);
    connect(m_molecule, &QtGui::Molecule::changed, this,
            &MainWindow::markMoleculeDirty, Qt::UniqueConnection);

    // The undo stack can change without the molecule emitting changed(): a
    // macro (e.g. a whole AutoOpt run) only becomes undoable when it closes.
    // Follow the stack itself so Undo/Redo never go stale.
    QUndoStack* stack = &m_molecule->undoMolecule()->undoStack();
    connect(stack, &QUndoStack::canUndoChanged, this,
            &MainWindow::activeMoleculeEdited, Qt::UniqueConnection);
    connect(stack, &QUndoStack::canRedoChanged, this,
            &MainWindow::activeMoleculeEdited, Qt::UniqueConnection);
    connect(stack, &QUndoStack::undoTextChanged, this,
            &MainWindow::activeMoleculeEdited, Qt::UniqueConnection);
    connect(stack, &QUndoStack::redoTextChanged, this,
            &MainWindow::activeMoleculeEdited, Qt::UniqueConnection);
  }

  // Plugins that take up the molecule may report changes. Those are no edits.
  SavedState::of(m_molecule)->setIgnoreChanges(true);
  emit moleculeChanged(m_molecule);
  SavedState::of(m_molecule)->setIgnoreChanges(false);
  m_moleculeDirty = m_molecule->property(dirtyProperty).toBool();
  updateWindowTitle();
  m_moleculeModel->setActiveMolecule(m_molecule);
  m_layerModel->addMolecule(m_molecule);
  // only set the default values if there is nothing setup
  // 1 layer (layerCount) and 1º layer + add items
  if (m_layerModel->layerCount() == 1 && m_layerModel->items() == 2) {
    setDefaultViews(m_multiViewWidget);
    refreshDisplayTypes();
  }

  ActiveObjects::instance().setActiveMolecule(m_molecule);

  // Never the molecule that was just connected above.
  if (oldMolecule && oldMolecule != mol) {
    oldMolecule->disconnect(this);
    oldMolecule->undoMolecule()->undoStack().disconnect(this);
  }

  // start the autosave timer
  if (!m_skipAutosave)
    startAutosaveTimer();

  // Check if the molecule needs to update the current one.
  QWidget* w = m_multiViewWidget->activeWidget();
  if (auto* glWidget = qobject_cast<QtOpenGL::GLWidget*>(w)) {
    setWidgetMolecule(glWidget, mol);
    glWidget->setFocus();
  }
}

void MainWindow::setOpenedMolecule(Molecule* mol)
{
  if (!mol)
    return;

  // A blank document that was never touched has nothing to lose: the opened
  // file takes its place, unless a save is still using it. The dirty state is
  // read before setMolecule() swaps it for the new molecule's.
  Molecule* previous = m_molecule;
  const bool replacePrevious = previous != nullptr && previous != mol &&
                               previous->atomCount() == 0 && !m_moleculeDirty &&
                               previous != m_moleculeBeingSaved;

  setMolecule(mol);

  if (replacePrevious)
    closeMolecule(previous);
}

void MainWindow::markMoleculeDirty(unsigned int changes)
{
  // Always refresh the undo/redo text (selection pushes undo commands), but
  // selecting atoms shouldn't prompt the user to save.
  activeMoleculeEdited();
  const unsigned int selection = QtGui::Molecule::Selection;
  if ((changes & ~selection) == 0)
    return;
  if (!m_moleculeDirty) {
    m_moleculeDirty = true;
    updateWindowTitle();
  }
}

void MainWindow::refreshDisplayTypes()
{
  m_layerModel->updateRows();
  // remember where keyboard focus was, so we can put it back afterwards
  QPointer<QWidget> previousFocus = QApplication::focusWidget();
  // force m_sceneTreeView update (update doesn't update the checkbox)
  m_sceneTreeView->setFocus();
  if (m_activeScenePlugin != nullptr) {
    m_viewDock->setWidget(m_activeScenePlugin->setupWidget());
  }
  // restore focus to where the user was (it may have been the old view dock
  // widget, which is now hidden or deleted); otherwise use the 3D view
  if (previousFocus != nullptr && previousFocus->isVisible())
    previousFocus->setFocus();
  else if (QWidget* view = m_multiViewWidget->activeWidget())
    view->setFocus();
  else
    m_layerTreeView->setFocus();
}

void MainWindow::markMoleculeClean()
{
  if (m_moleculeDirty) {
    m_moleculeDirty = false;
    updateWindowTitle();
  }
}

void MainWindow::updateWindowTitle()
{
  QString fileName = tr("Untitled");

  if (m_molecule && m_molecule->hasData("fileName"))
    fileName = QString::fromStdString(m_molecule->data("fileName").toString());

  setWindowTitle(tr("%1%2 - Avogadro %3",
                    "window title: %1 = file name, %2 = • for "
                    "modified file, %3 = Avogadro version")
                   .arg(QFileInfo(fileName).fileName())
                   .arg(m_moleculeDirty ? "•" : "")
                   .arg(AvogadroApp_VERSION));
}

#ifdef QTTESTING
void MainWindow::playTest(const QString& fileName, bool exit)
{
  m_testFile = fileName;
  m_testExit = exit;

  QTimer::singleShot(200, this, SLOT(playTest()));
}
#endif

void MainWindow::writeSettings()
{
  QSettings settings;
  settings.beginGroup("MainWindow");
  settings.setValue("size", size());
  settings.setValue("pos", pos());
  settings.setValue("perspective", m_viewPerspective->isChecked());
  settings.endGroup();
  settings.setValue("recentFiles", m_recentFiles);

  // save which docks are visible
  settings.setValue("viewDock", m_viewDock->isVisible());
  settings.setValue("toolDock", m_toolDock->isVisible());
  settings.setValue("sceneDock", m_sceneDock->isVisible());
  settings.setValue("layerDock", m_layerDock->isVisible());
  settings.setValue("moleculeDock", m_moleculeDock->isVisible());

  // save the enabled scene / render plugins
  if (auto* glWidget =
        qobject_cast<GLWidget*>(m_multiViewWidget->activeWidget())) {

    const ScenePluginModel* sceneModel = &glWidget->sceneModel();
    for (auto plugin : sceneModel->scenePlugins()) {
      QString settingsKey("MainWindow/" + plugin->objectName());
      settings.setValue(settingsKey, plugin->isEnabled());
    }
  }
}

void MainWindow::setLocale(const QString& locale)
{
  QSettings settings;
  if (locale.isEmpty()) {
    settings.remove("locale"); // system is the default
  } else {
    settings.setValue("locale", locale);
  }

  QMessageBox::information(this, tr("Restart needed"),
                           tr("Please restart Avogadro to use the new "
                              "language."));
}

void MainWindow::readSettings()
{
  QSettings settings;
  settings.beginGroup("MainWindow");
  // The default must be wide enough for the toolbars to fit on one row
  QSize defaultSize(1024, 768);
  if (QScreen* screen = QGuiApplication::primaryScreen())
    defaultSize = defaultSize.boundedTo(screen->availableGeometry().size());
  resize(settings.value("size", defaultSize).toSize());
  move(settings.value("pos", QPoint(20, 20)).toPoint());
  settings.endGroup();
  m_recentFiles = settings.value("recentFiles", QStringList()).toStringList();

  ensureWindowOnScreen();
}

void MainWindow::ensureWindowOnScreen()
{
  // If the window is not accessible on any available screen
  // (e.g. it was on a monitor that is no longer connected),
  // move it to the primary screen.
  const QRect windowGeom = frameGeometry();
  for (const QScreen* screen : QGuiApplication::screens()) {
    const QRect intersection =
      screen->availableGeometry().intersected(windowGeom);
    if (intersection.width() >= 100 && intersection.height() >= 50)
      return; // window is accessible — nothing to do
  }

  QScreen* primaryScreen = QGuiApplication::primaryScreen();
  // We should always have a primary screen, but just in case
  if (primaryScreen) {
    const QRect primary = primaryScreen->availableGeometry();
    move(primary.topLeft() + QPoint(20, 20));
  }
}

void MainWindow::openFile()
{
  if (!saveFileIfNeeded())
    return;

  QString filter(QString("%1 (*.cml);;%2 (*.cjson)")
                   .arg(tr("Chemical Markup Language"))
                   .arg(tr("Chemical JSON")));

  QSettings settings;
  QString dir = settings.value("MainWindow/lastOpenDir").toString();

  QString fileName =
    QFileDialog::getOpenFileName(this, tr("Open chemical file"), dir, filter);

  if (fileName.isEmpty()) // user cancel
    return;

  QFileInfo info(fileName);
  dir = info.absoluteDir().absolutePath();
  settings.setValue("MainWindow/lastOpenDir", dir);

  // Create one of our readers to read the file:
  QString extension = chemicalSuffix(fileName);
  FileFormat* reader = nullptr;
  if (extension == "cml")
    reader = new Io::CmlFormat;
  else if (extension == "cjson")
    reader = new Io::CjsonFormat;

  if (!openFile(fileName, reader)) {
    warnUser(Severity::Information, tr("Cannot open file"),
             tr("Can't open supplied file %1").arg(fileName));
  }
}

void MainWindow::importFile()
{
  if (!saveFileIfNeeded())
    return;

  QSettings settings;
  QString dir = settings.value("MainWindow/lastOpenDir").toString();

  FileFormatDialog::FormatFilePair reply =
    QtGui::FileFormatDialog::fileToRead(this, tr("Open Molecule"), dir);

  if (reply.first == nullptr) // user cancel
    return;

  dir = QFileInfo(reply.second).absoluteDir().absolutePath();
  settings.setValue("MainWindow/lastOpenDir", dir);

  if (!openFile(reply.second, reply.first->newInstance())) {
    warnUser(Severity::Information, tr("Cannot open file"),
             tr("Can't open supplied file %1").arg(reply.second));
  }
}

bool MainWindow::openFile(const QString& fileName, Io::FileFormat* reader)
{
  if (fileName.isEmpty()) {
    delete reader;
    return false;
  }

  // Only one read can be in flight, so this file waits its turn.
  // backgroundReaderFinished() opens the queued files.
  if (m_fileReadThread != nullptr) {
    delete reader;
    m_queuedFiles.append(fileName);
    return true;
  }

  if (reader == nullptr) {
    const Io::FileFormat* format = QtGui::FileFormatDialog::findFileFormat(
      this, tr("Select file reader"), fileName,
      FileFormat::File | FileFormat::Read, "Avogadro:");
    if (format)
      reader = format->newInstance();
  }
  if (!reader)
    return false;

  QString ident = QString::fromStdString(reader->identifier());
  if (CrashReporter::isAvailable()) {
    CrashReporter::addBreadcrumb(QStringLiteral("file"),
                                 QStringLiteral("open format=%1").arg(ident));
  }

  // Prepare the background thread to read in the selected file.
  m_fileReadThread = new QThread(this);
  m_threadedReader = new BackgroundFileFormat(reader);
  m_fileReadMolecule = new Molecule(this);
  // make sure the filename is UTF-8 for serialization
  m_fileReadMolecule->setData("fileName", fileName.toStdString());
  m_threadedReader->moveToThread(m_fileReadThread);
  m_threadedReader->setMolecule(m_fileReadMolecule);
  m_threadedReader->setFileName(fileName);

  // Setup a progress dialog in case file loading is slow
  m_readProgressDialog = new QProgressDialog(this);
  m_readProgressDialog->setRange(0, 0);
  m_readProgressDialog->setValue(0);
  m_readProgressDialog->setMinimumDuration(750);
  m_readProgressDialog->setWindowTitle(tr("Reading File"));
  m_readProgressDialog->setLabelText(
    tr("Opening file '%1'\nwith '%2'").arg(fileName).arg(ident));
  /// @todo Add API to abort file ops
  m_readProgressDialog->setCancelButton(nullptr);

  // Some readers (e.g. Generic Output) only know which program wrote the file
  // after they start parsing it, so poll for a better identifier and refresh
  // the label once it changes. The timer is a child of the dialog, so it goes
  // away with it, and the guards cover a read finishing between timeouts.
  QPointer<QProgressDialog> dialog(m_readProgressDialog);
  QPointer<BackgroundFileFormat> backgroundReader(m_threadedReader);
  auto* identifierTimer = new QTimer(m_readProgressDialog);
  identifierTimer->setInterval(1000);
  connect(
    identifierTimer, &QTimer::timeout, this,
    [dialog, backgroundReader, identifierTimer, fileName, ident] {
      if (dialog.isNull() || backgroundReader.isNull()) {
        identifierTimer->stop();
        return;
      }
      QString current =
        QString::fromStdString(backgroundReader->fileFormat()->identifier());
      if (current == ident)
        return;
      dialog->setLabelText(
        MainWindow::tr("Opening file '%1'\nwith '%2'").arg(fileName, current));
      identifierTimer->stop();
    });
  identifierTimer->start();

  connect(m_fileReadThread, &QThread::started, m_threadedReader,
          &BackgroundFileFormat::read);
  // Direct, so that the thread stops even if this one no longer handles events.
  connect(m_threadedReader, &BackgroundFileFormat::finished, m_fileReadThread,
          &QThread::quit, Qt::DirectConnection);
  connect(m_fileReadThread, &QThread::finished, this,
          &MainWindow::backgroundReaderFinished);

  // Start the file operation
  m_fileReadThread->start();
  m_readProgressDialog->show();

  return true;
}

void MainWindow::setDefaultFileDialogPath(const QString& path)
{
  if (path.isEmpty())
    return;

  QFileInfo info(path);
  QString dir = info.isDir() ? path : info.absolutePath();

  QSettings settings;
  settings.setValue("MainWindow/lastOpenDir", dir);
  settings.setValue("MainWindow/lastSaveDir", dir);
}

void MainWindow::backgroundReaderFinished()
{
  QString fileName = m_threadedReader->fileName();
  if (m_readProgressDialog->wasCanceled()) {
    delete m_fileReadMolecule;
  } else if (m_threadedReader->success()) {
    const bool recovered = !fileName.isEmpty() && isAutosaveFile(fileName);
    if (recovered) {
      // A recovered autosave is an unsaved document, not a file called
      // "..._autosave.cjson": leave it untitled and let the molecule own the
      // autosave file, so further autosaves overwrite it and it is removed once
      // the document is saved or discarded.
      m_fileReadMolecule->setData("fileName", Core::Variant());
      m_fileReadMolecule->setProperty(autosaveProperty,
                                      QFileInfo(fileName).fileName());
      // Unsaved work: dirty, and undoing to an empty stack must not discard it.
      m_fileReadMolecule->setProperty(recoveredProperty, true);
      m_fileReadMolecule->setProperty(dirtyProperty, true);
    } else if (!fileName.isEmpty()) {
      // Make sure the fileName is UTF-8 for serialization
      m_fileReadMolecule->setData("fileName", fileName.toStdString());
      m_recentFiles.prepend(fileName);
      updateRecentFiles();
    } else {
      m_fileReadMolecule->setData("fileName", Core::Variant());
    }

    setOpenedMolecule(m_fileReadMolecule);

    // check if the modelView is set
    if (m_fileReadMolecule->hasData("modelView")) {
      MatrixX m = m_fileReadMolecule->data("modelView").value<MatrixX>();
      // convert to an Affine3f for the camera
      Eigen::Affine3f a;
      a.matrix() = m.cast<float>();

      if (auto* glWidget = qobject_cast<QtOpenGL::GLWidget*>(
            m_multiViewWidget->activeWidget())) {
        glWidget->renderer().camera().setModelView(a);
        glWidget->requestUpdate();
      }
    }
    // and the projection matrix
    if (m_fileReadMolecule->hasData("projection")) {
      MatrixX m = m_fileReadMolecule->data("projection").value<MatrixX>();
      // convert to an Affine3f for the camera
      Eigen::Affine3f a;
      a.matrix() = m.cast<float>();

      if (auto* glWidget = qobject_cast<QtOpenGL::GLWidget*>(
            m_multiViewWidget->activeWidget())) {
        glWidget->renderer().camera().setProjection(a);
        glWidget->requestUpdate();
      }
    }

    statusBar()->showMessage(tr("Molecule loaded (%1 atoms, %2 bonds)")
                               .arg(m_molecule->atomCount())
                               .arg(m_molecule->bondCount()),
                             5000);
  } else {
    if (dialogsSkipped()) {
      qWarning("--skip-dialogs: skipped 'File error' dialog; error while "
               "reading file '%s': %s",
               qPrintable(fileName), qPrintable(m_threadedReader->error()));
    } else {
      QMessageBox::critical(this, tr("File error"),
                            tr("Error while reading file '%1':\n%2")
                              .arg(fileName)
                              .arg(m_threadedReader->error()));
    }
    delete m_fileReadMolecule;
  }
  deleteFileThread(m_fileReadThread, m_threadedReader);
  m_fileReadThread = nullptr;
  m_threadedReader = nullptr;
  m_fileReadMolecule = nullptr;
  m_readProgressDialog->hide();
  m_readProgressDialog->deleteLater();
  m_readProgressDialog = nullptr;

  reassignCustomElements();

  if (!m_queuedFiles.empty())
    readQueuedFiles();
}

bool MainWindow::backgroundWriterFinished()
{
  QString fileName = m_threadedWriter->fileName();
  // Null if the document was closed while the write ran. Do not use the
  // writer's molecule() here: it would be dangling then.
  QPointer<QtGui::Molecule> writtenMolecule = m_moleculeBeingSaved;
  bool success = false;
  bool savedState = false;
  QString errorMessage;
  if (!m_writeProgressDialog->wasCanceled()) {
    if (m_threadedWriter->success()) {
      statusBar()->showMessage(
        tr("Saved file %1", "%1 = filename").arg(fileName));
      if (writtenMolecule)
        writtenMolecule->setData("fileName", fileName.toStdString());
      // Edits made while the write ran are not in the file (see saveFileAs()).
      savedState =
        writtenMolecule && SavedState::of(writtenMolecule)->writeSucceeded();
      // The written molecule is normally the active one, but may not be if the
      // user switched while the write ran.
      if (savedState && writtenMolecule == m_molecule)
        markMoleculeClean();
      else if (savedState)
        writtenMolecule->setProperty(dirtyProperty, false);
      updateWindowTitle();
      m_recentFiles.prepend(fileName);
      updateRecentFiles();
      success = true;
    } else {
      // Under --skip-dialogs the error reaches a waiting RPC caller through
      // commandCompleted() below.
      errorMessage = m_threadedWriter->error();
      warnUser(
        Severity::Critical, tr("Error saving file"),
        tr("Error while saving '%1':\n%2", "%1 = file name, %2 = error message")
          .arg(fileName)
          .arg(errorMessage));
    }
  } else {
    errorMessage = tr("The save was canceled.");
  }
  deleteFileThread(m_fileWriteThread, m_threadedWriter);
  m_fileWriteThread = nullptr;
  m_threadedWriter = nullptr;
  m_moleculeBeingSaved = nullptr;
  m_writeProgressDialog->deleteLater();
  m_writeProgressDialog = nullptr;

  // On successful save (or Save As) the autosave is obsolete. The next autosave
  // picks a new name, which follows the new file name.
  if (success) {
    if (savedState)
      removeAutosave(writtenMolecule);
    if (writtenMolecule)
      writtenMolecule->setProperty(recoveredProperty, QVariant());
  } else if (writtenMolecule &&
             mayHaveChangedFile(*writtenMolecule, fileName)) {
    SavedState::of(writtenMolecule)->forget();
  }

  // Report back to a script that is waiting on this export via RPC, the
  // same way a plugin command does.
  if (m_pendingExportToken != 0) {
    const quint64 token = m_pendingExportToken;
    m_pendingExportToken = 0;
    QVariantMap result;
    result["fileName"] = fileName;
    emit commandCompleted(token, success, errorMessage, result);
  }

  if (m_closeAfterSave) {
    m_closeAfterSave = false;
    QTimer::singleShot(0, this, &QWidget::close);
  }

  return success;
}

void MainWindow::removeAutosave(QtGui::Molecule* molecule)
{
  if (!molecule)
    return;

  const QString name = molecule->property(autosaveProperty).toString();
  if (name.isEmpty())
    return;

  // Only ever the file this molecule wrote, in either (plain / gzip) form.
  const QDir dir(autosaveDirPath());
  QFile::remove(dir.absoluteFilePath(name));
  QFile::remove(dir.absoluteFilePath(otherAutosaveForm(name)));
  molecule->setProperty(autosaveProperty, QVariant());
}

QString MainWindow::autosaveNameFor(QtGui::Molecule* molecule)
{
  QString name = molecule->property(autosaveProperty).toString();
  if (!name.isEmpty())
    return name;

  QString prefix;
  if (molecule->hasData("fileName")) {
    prefix =
      QFileInfo(QString::fromStdString(molecule->data("fileName").toString()))
        .baseName()
        .left(60);
  } else {
    QString formula = QString::fromStdString(molecule->formula());
    formula.remove(QRegularExpression("[^A-Za-z0-9]")); // sanitize
    prefix = tr("untitled") + formula.left(60);
  }
  if (prefix.isEmpty())
    prefix = tr("untitled");

  // A random token, chosen once, keeps documents apart even when they share a
  // base name (or a formula). Retry on the unlikely collision with a file
  // already there.
  const QDir dir(autosaveDirPath());
  for (int attempt = 0; attempt < 100; ++attempt) {
    const QString token =
      QString::number(QRandomGenerator::global()->generate(), 16)
        .rightJustified(8, QLatin1Char('0'));
    name = prefix + "_" + token + autosaveSuffix();
    if (!dir.exists(name) && !dir.exists(otherAutosaveForm(name)))
      break;
  }
  molecule->setProperty(autosaveProperty, name);
  return name;
}

static bool copyDirectoryRecursively(const QString& srcPath,
                                     const QString& dstPath)
{
  QDir srcDir(srcPath);
  if (!srcDir.exists())
    return false;

  if (!QDir().mkpath(dstPath))
    return false;

  const QStringList entries =
    srcDir.entryList(QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot);
  QDir dstDir(dstPath);
  for (const QString& entry : entries) {
    // Never carry a dot entry across. Those names are reserved for the
    // Python environment at the destination, which is preserved rather than
    // replaced, and QDir::Hidden would not agree across platforms about
    // which of them are listed here in the first place.
    if (entry.startsWith(QLatin1Char('.')))
      continue;
    const QString src = srcDir.filePath(entry);
    const QString dst = dstDir.filePath(entry);
    if (QFileInfo(src).isDir()) {
      if (!copyDirectoryRecursively(src, dst))
        return false;
    } else {
      if (!QFile::copy(src, dst))
        return false;
    }
  }
  return true;
}

// Rank of the PEP 440 suffix that follows a version's release numbers, and,
// in @p number, the release count that goes with it. QVersionNumber stops at
// the first non-digit and ignores everything after it, so without this a
// 2.0.0 release would never replace the 2.0.0rc1 that preceded it. The
// ordering is PEP 440's:
//   2.0.dev1 < 2.0a1 < 2.0b1 < 2.0rc1 < 2.0 < 2.0.post1
// Epochs and local versions are not handled: a local version ("+abc") does
// not order against the release it is built from, so it ranks as final.
static int versionSuffixRank(QString suffix, int& number)
{
  number = 0;

  // PEP 440 allows ".", "-" and "_" as separators before the marker.
  suffix = suffix.toLower();
  while (!suffix.isEmpty() &&
         (suffix.at(0) == QLatin1Char('.') ||
          suffix.at(0) == QLatin1Char('-') || suffix.at(0) == QLatin1Char('_')))
    suffix.remove(0, 1);

  // A marker that is a prefix of another must come after it, so that "alpha"
  // is not read as "a", "preview" as "pre", or "rc"/"rev" as "r".
  static const struct
  {
    const char* marker;
    int rank;
  } markers[] = { { "dev", 0 }, { "alpha", 1 },   { "a", 1 },   { "beta", 2 },
                  { "b", 2 },   { "preview", 3 }, { "pre", 3 }, { "rc", 3 },
                  { "c", 3 },   { "post", 5 },    { "rev", 5 }, { "r", 5 } };

  constexpr int finalRank = 4;
  for (const auto& marker : markers) {
    const QLatin1String name(marker.marker);
    if (!suffix.startsWith(name))
      continue;
    // Digits after the marker are its release count ("rc2" beats "rc1").
    number = QStringView(suffix).mid(name.size()).toInt();
    return marker.rank;
  }

  // No marker: a plain release, or something we do not recognise and must
  // not invent an ordering for.
  return finalRank;
}

// Whether @p bundled is a strictly newer release than @p installed. An
// installed version that is missing or unreadable counts as older: that copy
// is damaged, and replacing it is the repair.
static bool isNewerVersion(const QString& bundled, const QString& installed)
{
  if (installed.isEmpty())
    return true;

  qsizetype bundledSuffix = 0;
  qsizetype installedSuffix = 0;
  const QVersionNumber bundledVersion =
    QVersionNumber::fromString(bundled, &bundledSuffix);
  const QVersionNumber installedVersion =
    QVersionNumber::fromString(installed, &installedSuffix);

  // Nothing numeric to compare (a date, a git hash): only an exact match can
  // safely be called "not newer".
  if (bundledVersion.isNull() || installedVersion.isNull())
    return bundled != installed;

  const int release = QVersionNumber::compare(bundledVersion, installedVersion);
  if (release != 0)
    return release > 0;

  // Same release numbers, so the suffixes decide.
  int bundledNumber = 0;
  int installedNumber = 0;
  const int bundledRank =
    versionSuffixRank(bundled.mid(bundledSuffix), bundledNumber);
  const int installedRank =
    versionSuffixRank(installed.mid(installedSuffix), installedNumber);

  if (bundledRank != installedRank)
    return bundledRank > installedRank;
  return bundledNumber > installedNumber;
}

// Delete a package's own files, leaving anything whose name starts with a dot
// (.pixi, .venv) in place: the Python environment is expensive to rebuild,
// and installing the package again repairs it against the new manifest.
// Entries are matched by name rather than by QDir::Hidden, whose meaning
// differs between platforms.
static void removePackageFiles(const QString& dirPath)
{
  QDir dir(dirPath);
  const QStringList entries =
    dir.entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot);
  for (const QString& entry : entries) {
    if (entry.startsWith(QLatin1Char('.')))
      continue;
    const QString path = dir.filePath(entry);
    if (QFileInfo(path).isDir())
      QDir(path).removeRecursively();
    else
      QFile::remove(path);
  }
}

// Move every entry of @p srcPath into @p dstPath, creating it if needed.
// Staging sits beside the destination on the same filesystem, so each move is
// a rename rather than a second copy. Nothing staged is a dot entry, so the
// Python environment left in place at the destination is never in the way.
static bool movePackageFiles(const QString& srcPath, const QString& dstPath)
{
  if (!QDir().mkpath(dstPath))
    return false;

  QDir srcDir(srcPath);
  QDir dstDir(dstPath);
  const QStringList entries =
    srcDir.entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot);
  bool moved = true;
  for (const QString& entry : entries) {
    if (!QDir().rename(srcDir.filePath(entry), dstDir.filePath(entry)))
      moved = false;
  }
  return moved;
}

static qint64 recursiveDirSize(const QString& dirPath)
{
  // Surprised this doesn't already exist with Qt...
  qint64 size = 0;
  QDir dir(dirPath);
  const auto fileInfos = dir.entryInfoList(QDir::Files | QDir::Dirs |
                                           QDir::Hidden | QDir::NoDotAndDotDot);
  for (const QFileInfo& fi : fileInfos) {
    if (fi.isDir())
      size += recursiveDirSize(fi.absoluteFilePath());
    else
      size += fi.size();
  }
  return size;
}

void MainWindow::loadPackages()
{
  QSettings settings;
  settings.beginGroup("MainWindow");
  bool firstRun = settings.value("firstRun", true).toBool();
  settings.endGroup();

  // if it's the first run, see if there's anything in the plugins directory
  // .. we should ask the user to remove it
  const QString writeableDir =
    QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
  if (firstRun) {
    // Check for old files/directories from previous Avogadro versions
    // (before the migration to the "plugins" subdirectory)
    QDir appDataDir(writeableDir);
    if (appDataDir.exists()) {
      QStringList oldEntries;
      const auto entries = appDataDir.entryList(
        QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot);
      for (const QString& entry : entries) {
        // Skip the new "plugins" directory
        if (entry == QStringLiteral("plugins"))
          continue;
        else if (entry == QStringLiteral("autosave"))
          continue;
        oldEntries << entry;
      }

      if (!oldEntries.isEmpty()) {
        // Calculate total disk space used by old entries
        qint64 totalBytes = 0;
        for (const QString& entry : oldEntries) {
          QString path = appDataDir.filePath(entry);
          QFileInfo info(path);
          if (info.isDir())
            totalBytes += recursiveDirSize(path);
          else
            totalBytes += info.size();
        }
        QString sizeStr = QLocale().formattedDataSize(
          totalBytes, 1, QLocale::DataSizeTraditionalFormat);

        if (dialogsSkipped()) {
          qInfo("--skip-dialogs: skipped 'Found Previous Avogadro Files' "
                "dialog; assuming 'Keep Files'.");
        } else {
          QMessageBox msgBox(this);
          msgBox.setWindowTitle(tr("Found Previous Avogadro Files"));
          msgBox.setText(
            tr("Files from a previous version of Avogadro were found in "
               "the plugins directory, using %1 of space.\n\n"
               "These files are no longer needed and can be safely removed.")
              .arg(sizeStr));
          msgBox.setDetailedText(oldEntries.join(QStringLiteral("\n")));
          msgBox.setStandardButtons(QMessageBox::Yes | QMessageBox::No);
          msgBox.setDefaultButton(QMessageBox::Yes);
          msgBox.setButtonText(QMessageBox::Yes, tr("Remove Old Files"));
          msgBox.setButtonText(QMessageBox::No, tr("Keep Files"));

          if (msgBox.exec() == QMessageBox::Yes) {
            for (const QString& entry : oldEntries) {
              QString path = appDataDir.filePath(entry);
              QFileInfo info(path);
              if (info.isDir())
                QDir(path).removeRecursively();
              else
                QFile::remove(path);
            }
          }
        }
      }
    }
  }

  // Writable user plugin directory (create if needed)
  const QString writablePluginsDir = writeableDir + QStringLiteral("/plugins");
  QDir().mkpath(writablePluginsDir);

  // Bundled (potentially read-only) plugin directory relative to the app
  const QString bundledPluginsDir =
    QCoreApplication::applicationDirPath() + QStringLiteral("/../") +
    QtGui::Utilities::libraryDirectory() + QStringLiteral("/avogadro2/plugins");

  // Copy bundled packages to the writable location if not already present.
  // This handles read-only filesystems (AppImage, admin installs, etc.) in
  // which pixi/pip cannot create .pixi/.venv environments in the bundled path.

  // Staging area for package copies. It sits outside the plugin directory so
  // that a leftover from an interrupted copy is never scanned as a package in
  // its own right, and under the same root so that moving files out of it is
  // a rename rather than a second copy.
  const QString stagingDir = writeableDir + QStringLiteral("/staging");

  QDir bundledDir(bundledPluginsDir);
  if (bundledDir.exists()) {
    const QStringList subdirs =
      bundledDir.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QString& subdir : subdirs) {
      const QString srcPath = bundledDir.absoluteFilePath(subdir);
      // Only copy directories that look like packages
      if (!QDir(srcPath).exists(QStringLiteral("pyproject.toml")))
        continue;
      const QString dstPath = writablePluginsDir + QLatin1Char('/') + subdir;

      // Refresh the copy when the bundled package is a newer release, not
      // only when there is no copy at all: an Avogadro upgrade ships fixes to
      // these packages (a missing [tool.pixi] table, a renamed entry point),
      // and a copy made by an older version would otherwise be kept for ever.
      //
      // The comparison is by version and never by content. The plugin
      // downloader installs into this very directory, so a package the user
      // has updated themselves must not be reverted to the bundled copy —
      // and with only content to go on, every launch would revert it again.
      const QString bundledVersion =
        QtGui::PackageManager::packageVersion(srcPath);
      if (bundledVersion.isEmpty())
        continue; // unreadable; leave whatever is already installed alone

      const bool haveCopy = QDir(dstPath).exists();
      if (haveCopy &&
          !isNewerVersion(bundledVersion,
                          QtGui::PackageManager::packageVersion(dstPath)))
        continue;

      // Copy into a staging directory first. Copying straight over the
      // installed package would destroy a working one the moment anything
      // went wrong part way through — and since a half-copy can already
      // carry the bundled version in its pyproject.toml, nothing above would
      // ever offer to repair it.
      const QString stagePath = stagingDir + QLatin1Char('/') + subdir;
      QDir(stagePath).removeRecursively(); // leftovers from an interrupted run
      if (!copyDirectoryRecursively(srcPath, stagePath)) {
        qWarning() << "Failed to stage bundled package" << srcPath << "at"
                   << stagePath;
        QDir(stagePath).removeRecursively();
        continue; // whatever is installed stays as it was
      }

      qDebug() << (haveCopy ? "Refreshing bundled package"
                            : "Copying bundled package")
               << subdir;

      // Only now replace the package's own files, so that the window in
      // which the destination is incomplete is a few renames wide. Dot
      // entries are left alone throughout: the Python environment is
      // expensive to rebuild, and the install pass below repairs it against
      // the new manifest.
      removePackageFiles(dstPath);
      if (!movePackageFiles(stagePath, dstPath)) {
        qWarning() << "Failed to install bundled package" << subdir << "into"
                   << dstPath;
      }
      QDir(stagePath).removeRecursively();
    }
    QDir(stagingDir).removeRecursively();
  }

  // Scan writable AppLocalDataLocation/plugins paths for new packages.
  // The bundled path is intentionally excluded — packages are copied above.
  QStringList dirs;
  const QStringList stdPaths =
    QStandardPaths::standardLocations(QStandardPaths::AppLocalDataLocation);
  for (const QString& dirStr : stdPaths) {
    dirs << dirStr + QStringLiteral("/plugins");
  }

  QtGui::PackageManager* pkgManager = QtGui::PackageManager::instance();
  QStringList newPackages;
  for (const QString& dir : dirs) {
#ifndef NDEBUG
    qDebug() << "Checking for packages in" << dir;
#endif
    newPackages.append(pkgManager->scanDirectory(dir));
  }

  // Filter out packages in non-writable directories (can't create .pixi/.venv)
  QStringList writablePackages;
  for (const QString& dir : newPackages) {
    if (QFileInfo(dir).isWritable())
      writablePackages << dir;
  }
  newPackages = writablePackages;

  // If there are new or updated packages, ask the user before installing
  if (!newPackages.isEmpty() && dialogsSkipped()) {
    qInfo("--skip-dialogs: skipped plugin setup/update prompt; assuming 'No' "
          "(%d package(s) not installed).",
          static_cast<int>(newPackages.size()));
  } else if (!newPackages.isEmpty()) {
    QStringList packageNames;
    foreach (const QString& dir, newPackages) {
      packageNames << QFileInfo(dir).baseName();
    }

    QMessageBox msgBox(this);

    if (firstRun) {
      msgBox.setWindowTitle(tr("Let’s finish your setup"));
      QString text(tr("Avogadro can generate input files for Gaussian, ORCA, "
                      "and other computational chemistry packages."));

#if defined(Q_OS_MAC) || defined(Q_OS_WIN)
      text.append(
        tr("This requires setup that will download and configure Python."));
#else
      text.append(tr("This requires setup to configure a Python environment."));
#endif

      msgBox.setText(text);
      msgBox.setInformativeText(tr("This may require an Internet connection."));
    } else {
      msgBox.setWindowTitle(tr("Install updated plugins?"));
      msgBox.setText(tr("The following plugins are available:"));
      msgBox.setInformativeText(tr("Would you like to update them?"));
      msgBox.setDetailedText(packageNames.join("\n"));
    }

#ifndef Q_OS_MAC
    // somehow on macOS this results in a non-native dialog
    msgBox.setIcon(QMessageBox::Question);
#endif
    msgBox.setStandardButtons(QMessageBox::Yes | QMessageBox::No);
    msgBox.setDefaultButton(QMessageBox::Yes);
    if (msgBox.exec() == QMessageBox::Yes) {
      pkgManager->installPackages(newPackages);
    }
  }

  // Skipping the dialogs is not an answer to them; ask again next time.
  if (!dialogsSkipped())
    settings.setValue("MainWindow/firstRun", false);

  // Load cached registrations so consumer plugins get their signals
#ifndef NDEBUG
  qDebug() << "Load registered packages";
#endif
  pkgManager->loadRegisteredPackages();
}

void MainWindow::checkAutosaveRecovery()
{
  QDir autosaveDir(autosaveDirPath());
  if (!autosaveDir.exists())
    return;

  QStringList autosaveFiles =
    autosaveDir.entryList(autosaveNameFilters(), QDir::Files);
  if (autosaveFiles.isEmpty())
    return; // great, nothing to do

  QMessageBox::StandardButton reply = QMessageBox::question(
    this, tr("Recover Autosaved Files"),
    tr("Autosave files were found from a previous session.\n"
       "Would you like to recover them?"),
    QMessageBox::Yes | QMessageBox::No);

  if (reply == QMessageBox::Yes) {
    // Open them one after another through the queue: each read replaces the
    // single in-flight reader state. backgroundReaderFinished() recognizes
    // these as recovered autosaves and hands each one to its molecule.
    for (const QString& file : autosaveFiles)
      m_queuedFiles.append(autosaveDir.absoluteFilePath(file));
    readQueuedFiles();
  }

  // Optionally, cleanup old autosaves
  if (reply == QMessageBox::No) {
    for (const QString& file : autosaveFiles)
      QFile::remove(autosaveDir.absoluteFilePath(file));
  }
}

void MainWindow::startAutosaveTimer()
{
  if (m_autosaveTimer)
    return;

  m_autosaveTimer = new QTimer(this);

  QSettings settings;
  int intervalMinutes = settings.value("autosave/interval", 2).toInt();
  int intervalMs = qMax(1, intervalMinutes) * 60 * 1000;

  connect(m_autosaveTimer, &QTimer::timeout, this,
          &MainWindow::autosaveDocument);
  m_autosaveTimer->start(intervalMs);
}

void MainWindow::toolActivated()
{
  if (auto* action = qobject_cast<QAction*>(sender())) {
    if (auto* glWidget =
          qobject_cast<GLWidget*>(m_multiViewWidget->activeWidget())) {
      const QString toolId = action->data().toString();
      glWidget->setActiveTool(toolId);
      if (CrashReporter::isAvailable()) {
        CrashReporter::addBreadcrumb(
          QStringLiteral("tool"), QStringLiteral("activated %1").arg(toolId));
      }
      if (glWidget->activeTool()) {
        m_toolDock->setWidget(glWidget->activeTool()->toolWidget());
        m_toolDock->setWindowTitle(action->text());
      }
      // Report the switch to the extensions (see also setActiveTool()).
      m_targets->activeToolChanged();
    }
  }
}

void MainWindow::viewConfigActivated() {}

void MainWindow::rendererInvalid()
{
  auto* widget = qobject_cast<GLWidget*>(sender());
  if (dialogsSkipped()) {
    qCritical("--skip-dialogs: OpenGL 4.0 or greater required, exiting. %s",
              qPrintable(widget ? widget->error() : tr("Unknown error")));
  } else {
    QMessageBox::warning(
      this, tr("Error: Failed to initialize OpenGL context"),
      tr("OpenGL 4.0 or greater required, exiting.\n\n%1")
        .arg(widget ? widget->error() : tr("Unknown error")));
  }
  // Process events, and then set a single shot timer. This is needed to ensure
  // the RPC server also exits cleanly.
  QApplication::processEvents();
  QTimer::singleShot(500, this, &QWidget::close);
}

void MainWindow::addLayer()
{
  m_layerModel->addLayer(m_molecule->undoMolecule());
}

void MainWindow::removeLayer(size_t layer)
{
  m_layerModel->removeLayerId(layer, m_molecule->undoMolecule());
  QWidget* w = m_multiViewWidget->activeWidget();
  if (auto* glWidget = qobject_cast<QtOpenGL::GLWidget*>(w))
    glWidget->updateScene();
}

void MainWindow::setActiveLayer(size_t layer)
{
  m_layerModel->setActiveLayerId(layer, m_molecule->undoMolecule());
}

void MainWindow::setLayerVisible(size_t layer, bool visible)
{
  m_layerModel->setLayerVisible(layer, visible);
  QWidget* w = m_multiViewWidget->activeWidget();
  if (auto* glWidget = qobject_cast<QtOpenGL::GLWidget*>(w))
    glWidget->updateScene();
}

void MainWindow::setLayerLocked(size_t layer, bool locked)
{
  m_layerModel->setLayerLocked(layer, locked);
}

bool MainWindow::layerIdFromOptions(const QVariantMap& options,
                                    QString* message, size_t* layer) const
{
  int value = 0;
  const IndexStatus status =
    indexFromOptions(options, QStringLiteral("layer"),
                     static_cast<int>(m_layerModel->layerCount()), &value);

  QString problem;
  switch (status) {
    case IndexStatus::Valid:
      *layer = static_cast<size_t>(value);
      return true;
    case IndexStatus::Missing:
      problem = tr("Missing 'layer' parameter.");
      break;
    case IndexStatus::NotWholeNumber:
      problem = tr("'layer' must be a whole number.");
      break;
    case IndexStatus::OutOfRange:
      problem = tr("'layer' %1 is out of range.").arg(value);
      break;
  }
  if (message != nullptr)
    *message = problem;
  return false;
}

void MainWindow::layerActivated(const QModelIndex& idx)
{
  m_layerModel->updateRows();
  if (idx.row() == m_layerModel->items() - 1) {
    addLayer();
  } else {
    const size_t layer = m_layerModel->layerForRow(idx.row());
    if (layer != MaxIndex) {
      if (idx.column() == QtGui::LayerModel::ColumnType::Name) {
        setActiveLayer(layer);
      } else if (idx.column() == QtGui::LayerModel::ColumnType::Remove) {
        if (m_layerModel->layerCount() > 1)
          removeLayer(layer);
      } else if (idx.column() == QtGui::LayerModel::ColumnType::Lock) {
        setLayerLocked(layer, !m_layerModel->layerLocked(layer));
      } else if (idx.column() == QtGui::LayerModel::ColumnType::Visible) {
        setLayerVisible(layer, !m_layerModel->layerVisible(layer));
      } else if (idx.column() == QtGui::LayerModel::ColumnType::Menu) {
        setActiveLayer(layer);
        if (m_sceneDock->isHidden()) {
          m_sceneDock->show();
          m_viewDock->show();
          resizeDocks({ m_sceneDock, m_viewDock }, { 250, 50 }, Qt::Vertical);
        } else {
          m_sceneDock->hide();
          m_viewDock->hide();
        }
      }
    }
  }
  refreshDisplayTypes();
}

void MainWindow::moleculeActivated(const QModelIndex& idx)
{
  QList<Molecule*> molecules = m_moleculeModel->molecules();
  if (idx.isValid() && idx.row() == molecules.size()) {
    newMolecule();
    return;
  }

  auto* obj = static_cast<QObject*>(idx.internalPointer());
  if (auto* mol = qobject_cast<Molecule*>(obj)) {
    if (idx.column() == 0)
      setMolecule(mol);

    // The second column is the close button.
    if (idx.column() == 1) {
      if (isModified(mol)) {
        // Show the molecule the question is about, then go back. The dialog
        // runs an event loop, so either molecule may be gone afterwards.
        QPointer<Molecule> closing(mol);
        QPointer<Molecule> previous(m_molecule);
        setMolecule(mol);
        const bool mayClose = saveFileIfNeeded();
        setMolecule(previous);
        if (!mayClose)
          return;
        mol = closing;
      }
      closeMolecule(mol);
    }
  }
}

void MainWindow::nextMolecule()
{
  QList<Molecule*> molecules = m_moleculeModel->molecules();
  // Only 1 molecule, do nothing
  if (molecules.size() < 2) {
    return;
  }

  int currentMol = molecules.indexOf(m_molecule);
  // -1 indicates our molecule isn't in the list.
  // Something has probably gone very wrong here if this is the case.
  if (currentMol < 0) {
    return;
  }
  // Modulo the total size because then if we are at the max we roll back to
  // zero.
  int nextMol = (currentMol + 1) % molecules.size();
  setMolecule(molecules[nextMol]);
}

void MainWindow::previousMolecule()
{
  QList<Molecule*> molecules = m_moleculeModel->molecules();
  // Only 1 molecule, do nothing
  if (molecules.size() < 2) {
    return;
  }

  int currentMol = molecules.indexOf(m_molecule);
  // -1 indicates our molecule isn't in the list.
  // Something has probably gone very wrong here if this is the case.
  if (currentMol < 0) {
    return;
  }
  // 0 is first molecule, e.g. (0 - 1 + 6) % 6 = 5 <- last molecule
  int prevMol = (currentMol - 1 + molecules.size()) % molecules.size();
  setMolecule(molecules[prevMol]);
}

namespace {
// First widget within pane (including the pane itself) that accepts Tab focus,
// or nullptr if there is none, e.g. the 3D view, or Display Type Settings
// if no Display Type is selected
QWidget* firstFocusableWidget(QWidget* pane)
{
  auto canFocus = [](QWidget* w) {
    return (w->focusPolicy() & Qt::TabFocus) && w->isEnabled() &&
           w->isVisible();
  };

  // in case a future pane is tab-focusable itself,
  // or if 3D-view becomes tab-focusable
  if (canFocus(pane))
    return pane;

  // The focus chain is the window's Tab order, a circular list;
  // take the first widget inside this pane that Tab would stop on
  for (QWidget* w = pane->nextInFocusChain(); w != pane;
       w = w->nextInFocusChain()) {
    if (pane->isAncestorOf(w) && canFocus(w))
      return w;
  }

  return nullptr;
}

// Rank of a dock area in the F6 cycle: top, left, right, then bottom,
// matching the order Tab moves through the window
int dockAreaRank(Qt::DockWidgetArea area)
{
  switch (area) {
    case Qt::TopDockWidgetArea:
      return 0;
    case Qt::LeftDockWidgetArea:
      return 1;
    case Qt::RightDockWidgetArea:
      return 2;
    case Qt::BottomDockWidgetArea:
      return 3;
    default:
      return 4;
  }
}

// Collect the 3D view plus every docked pane that is on screen, not floating
// and has something to focus. The 3D view comes first; the docks follow in
// on-screen order (by dock area: top, left, right, bottom; then
// top-to-bottom, then left-to-right within an area), so
// the cycle still matches what the user sees after panes are rearranged.
QList<QWidget*> visiblePanes(const QMainWindow* window, QWidget* view,
                             const QList<QDockWidget*>& docks)
{
  // Collect shown docks
  QList<QDockWidget*> shownDocks;
  for (QDockWidget* dock : docks) {
    if (dock == nullptr || !dock->isVisible() || dock->isFloating())
      continue;

    // A tabified dock that isn't the current tab is moved off screen rather
    // than hidden, so isVisible() is still true: check what is actually shown
    if (dock->visibleRegion().isEmpty())
      continue;

    if (firstFocusableWidget(dock) != nullptr)
      shownDocks << dock;
  }

  // Sort the visible docks
  auto dockSort = [window](QDockWidget* a, QDockWidget* b) {
    const int rankA = dockAreaRank(window->dockWidgetArea(a));
    const int rankB = dockAreaRank(window->dockWidgetArea(b));

    // Sort docks by dock location
    if (rankA != rankB)
      return rankA < rankB;

    // Docks are children of the main window, so geometry() is in window
    // coordinates and can be compared directly

    // For panes in left and right docks, sort top to bottom
    if (a->geometry().top() != b->geometry().top())
      return a->geometry().top() < b->geometry().top();

    // For panes in top and bottom docks, sort left to right
    return a->geometry().left() < b->geometry().left();
  };

  std::stable_sort(shownDocks.begin(), shownDocks.end(), dockSort);

  // Build the final visible pane list to cycle focus
  QList<QWidget*> panes;
  if (view != nullptr && view->isVisible())
    panes << view;
  for (QDockWidget* dock : shownDocks)
    panes << dock;
  return panes;
}

// Index of the pane containing the focus widget, or -1 if none does
int paneIndexWithFocus(const QList<QWidget*>& panes)
{
  QWidget* focused = QApplication::focusWidget();
  if (focused == nullptr)
    return -1;
  for (int i = 0; i < panes.size(); ++i) {
    if (panes[i] == focused || panes[i]->isAncestorOf(focused))
      return i;
  }
  return -1;
}

// Give focus to the first focusable widget within pane.
// Focus on the pane itself if it can be focused and it has no focusable
// widgets. (e.g., the 3D view)
void focusPaneWidget(QWidget* pane)
{
  QWidget* target = firstFocusableWidget(pane);
  (target != nullptr ? target : pane)->setFocus(Qt::ShortcutFocusReason);
}

} // namespace

void MainWindow::focusNextPane()
{
  const QList<QWidget*> panes = visiblePanes(
    this, m_multiViewWidget->activeWidget(),
    { m_toolDock, m_sceneDock, m_viewDock, m_moleculeDock, m_layerDock });
  // Only 1 pane (or none), nothing to cycle
  if (panes.size() < 2)
    return;

  int current = paneIndexWithFocus(panes);
  // Focus is not in any pane, so start at the 3D view
  if (current < 0) {
    focusPaneWidget(panes.first());
    return;
  }

  int nextPane = (current + 1) % panes.size();
  focusPaneWidget(panes[nextPane]);
}

void MainWindow::focusPreviousPane()
{
  const QList<QWidget*> panes = visiblePanes(
    this, m_multiViewWidget->activeWidget(),
    { m_toolDock, m_sceneDock, m_viewDock, m_moleculeDock, m_layerDock });
  // Only 1 pane (or none), nothing to cycle
  if (panes.size() < 2)
    return;

  int current = paneIndexWithFocus(panes);
  // Focus is not in any pane, so start at the 3D view
  if (current < 0) {
    focusPaneWidget(panes.first());
    return;
  }

  // 0 is the 3D view, e.g. (0 - 1 + 6) % 6 = 5 <- last pane
  int prevPane = (current - 1 + panes.size()) % panes.size();
  focusPaneWidget(panes[prevPane]);
}

void MainWindow::sceneItemActivated(const QModelIndex& idx)
{
  if (!idx.isValid())
    return;

  QSortFilterProxyModel* proxyModel =
    qobject_cast<QSortFilterProxyModel*>(m_sceneTreeView->model());
  if (!proxyModel)
    return;

  // get the source index
  QModelIndex sourceIdx = proxyModel->mapToSource(idx);
  if (!sourceIdx.isValid())
    return;

  QWidget* w = m_multiViewWidget->activeWidget();
  if (auto* glWidget = qobject_cast<QtOpenGL::GLWidget*>(w)) {
    const ScenePluginModel* sceneModel = &glWidget->sceneModel();
    if (sceneModel == nullptr)
      return;

    if (auto* plugin = sceneModel->scenePlugin(sourceIdx.row())) {
      m_viewDock->setWidget(plugin->setupWidget());
      m_viewDock->setWindowTitle(
        tr("%1 Settings",
           "settings for a particular display type like wireframe")
          .arg(plugin->name()));
      m_activeScenePlugin = plugin;
    }
  }
}

bool populatePluginModel(ScenePluginModel& model, QObject* p,
                         bool editOnly = false)
{
  if (!model.scenePlugins().empty())
    return false;

  QSettings settings;
  PluginManager* plugin = PluginManager::instance();
  QList<ScenePluginFactory*> scenePluginFactories =
    plugin->pluginFactories<ScenePluginFactory>();
  foreach (ScenePluginFactory* factory, scenePluginFactories) {
    ScenePlugin* scenePlugin = factory->createInstance(p);
    if (editOnly && scenePlugin) {
      if (scenePlugin->objectName() == "BallStick") {
        model.addItem(scenePlugin);
      } else {
        delete scenePlugin;
      }
    } else if (scenePlugin) {
      model.addItem(scenePlugin);
    }
  }
  return true;
}

template <class T>
bool populateTools(T* glWidget)
{
  if (!glWidget->tools().isEmpty())
    return false;
  PluginManager* plugin = PluginManager::instance();
  QList<ToolPluginFactory*> toolPluginFactories =
    plugin->pluginFactories<ToolPluginFactory>();
  foreach (ToolPluginFactory* factory, toolPluginFactories) {
    ToolPlugin* tool = factory->createInstance(QCoreApplication::instance());
    if (tool)
      glWidget->addTool(tool);
  }
  glWidget->setDefaultTool("Navigator");
  glWidget->setActiveTool("Navigator");
  return true;
}

void MainWindow::viewActivated(QWidget* widget)
{
  ActiveObjects::instance().setActiveWidget(widget);
  if (auto* glWidget = qobject_cast<GLWidget*>(widget)) {
    bool firstRun = populatePluginModel(glWidget->sceneModel(), this);
    QSortFilterProxyModel* proxyModel = new QSortFilterProxyModel(this);

    proxyModel->setSourceModel(&glWidget->sceneModel());
    m_sceneTreeView->setModel(proxyModel);
    m_sceneTreeView->setSortingEnabled(true);
    // column 1 is the name, column 0 is the checkbox
    m_sceneTreeView->sortByColumn(0, Qt::AscendingOrder);
    // tweak the size of columns
    m_sceneTreeView->header()->setSectionResizeMode(1, QHeaderView::Fixed);
    m_sceneTreeView->header()->resizeSection(1, 40);
    m_sceneTreeView->header()->setSectionResizeMode(0, QHeaderView::Stretch);

    populateTools(glWidget);

    foreach (ExtensionPlugin* extension, m_extensions) {
      extension->setScene(&glWidget->renderer().scene());
      extension->setCamera(&glWidget->renderer().camera());
      extension->setActiveWidget(glWidget);
    }

    if (firstRun) {
      setActiveTool("Navigator");
      glWidget->updateScene();
    } else {
      // Both models follow the view's molecule; m_molecule is only updated
      // below, so it may still be the previous view's molecule here.
      if (QtGui::Molecule* viewMolecule = glWidget->molecule()) {
        m_moleculeModel->setActiveMolecule(viewMolecule);
        m_layerModel->addMolecule(viewMolecule);
      }
      // Figure out the active tool - reflect this in the toolbar.
      ToolPlugin* tool = glWidget->activeTool();
      if (tool) {
        QString name = tool->objectName();
        foreach (QAction* action, m_toolToolBar->actions()) {
          action->setChecked(action->data().toString() == name);
        }
      }
    }
    if (m_molecule != glWidget->molecule() && glWidget->molecule()) {
      m_rwMolecule = nullptr;
      if (m_molecule)
        m_molecule->setProperty(dirtyProperty, m_moleculeDirty);
      m_molecule = glWidget->molecule();
      m_moleculeDirty = m_molecule->property(dirtyProperty).toBool();
      emit moleculeChanged(m_molecule);
      m_moleculeModel->setActiveMolecule(m_molecule);
      m_layerModel->addMolecule(m_molecule);
    }
    ActiveObjects::instance().setActiveGLWidget(glWidget);
  }
  updateWindowTitle();
  activeMoleculeEdited();
}

QSize MainWindow::activeViewSize() const
{
  QWidget* widget = m_multiViewWidget->activeWidget();
  return widget != nullptr ? widget->size() : QSize();
}

QtOpenGL::GLWidget* MainWindow::activeGLWidget() const
{
  return qobject_cast<GLWidget*>(m_multiViewWidget->activeWidget());
}

QImage MainWindow::renderToImage(const QtOpenGL::RenderOptions& options,
                                 QString* error)
{
  GLWidget* viewWidget = activeGLWidget();

  // Without an active GL view there is nothing to render; hand back a null
  // image so callers can report the failure rather than crash here.
  if (viewWidget == nullptr) {
    if (error != nullptr)
      *error = tr("There is no active 3D view to render.");
    return QImage();
  }

  QImage exportImage = viewWidget->renderImage(options, error);
  if (exportImage.isNull())
    return exportImage;

  // Now we embed molecular information into the file, if possible
  if (m_molecule && m_molecule->atomCount() < 1000) {
    string tmpCml;
    // CML is not the native format: leave hidden atoms out of the copy.
    std::unique_ptr<Core::Molecule> visible;
    const Core::Molecule* toWrite = m_molecule;
    if (hasHiddenAtoms(*m_molecule)) {
      visible = copyWithoutHiddenAtoms(*m_molecule);
      toWrite = visible.get();
    }
    bool ok =
      FileFormatManager::instance().writeString(*toWrite, tmpCml, "cml");
    if (ok)
      exportImage.setText("CML", tmpCml.c_str());
  }

  return exportImage;
}

void MainWindow::exportGraphics()
{
  // ask the user for a filename
  const QString pngFilter = tr("PNG") + " (*.png)";
  QStringList filters;
// Omit "common image formats" on Mac
#ifdef Q_OS_MAC
  filters
#else
  filters << tr("Common image formats") + " (*.png *.jpg *.jpeg)"
#endif
    << tr("All files") + " (* *.*)" << tr("BMP") + " (*.bmp)" << pngFilter
    << tr("JPEG") + " (*.jpg *.jpeg)";

  // Use QFileInfo to get the parts of the path we want
  QString baseFileName;
  if (m_molecule)
    baseFileName = m_molecule->data("fileName").toString().c_str();
  QFileInfo info(baseFileName);

  QSettings settings;
  QString dir = settings.value("MainWindow/lastExportDir").toString();
  if (dir.isEmpty() && !baseFileName.isEmpty())
    dir = info.absolutePath();

  QString initialPath = dir;
  if (!baseFileName.isEmpty()) {
    // "benzene.cjson.gz" suggests "benzene.png", not "benzene.cjson.png".
    const QString stem =
      QFileInfo(QString::fromStdString(
                  Io::stripCompressionSuffix(info.fileName().toStdString())))
        .completeBaseName();
    const QString suggested = stem + ".png";
    initialPath = dir.isEmpty() ? suggested : QDir(dir).filePath(suggested);
  }

  QString selectedFilter = pngFilter;
  QString fileName = QFileDialog::getSaveFileName(
    this, tr("Export Bitmap Graphics"), initialPath, filters.join(";;"),
    &selectedFilter);
  if (fileName.isEmpty())
    return;

  settings.setValue("MainWindow/lastExportDir",
                    QFileInfo(fileName).absolutePath());

  // Ask for the size (and background) of the image.
  // Exports have always been transparent, so that is the first-run default.
  QtOpenGL::ImageSizeDialog dialog(activeGLWidget(), "exportGraphics", true,
                                   false, this, true);
  if (dialog.exec() != QDialog::Accepted)
    return;

  QtOpenGL::RenderOptions options = dialog.renderOptions();
  // Formats without an alpha channel would flatten a transparent background
  // to black.
  const QString suffix = QFileInfo(fileName).suffix().toLower();
  if (suffix == "jpg" || suffix == "jpeg" || suffix == "bmp")
    options.transparentBackground = false;

  exportGraphics(fileName, options);
}

namespace {
// The view size (times the device pixel ratio) with a transparent background,
// which is what exports have always produced by default.
QtOpenGL::RenderOptions transparentViewOptions()
{
  QtOpenGL::RenderOptions options;
  options.transparentBackground = true;
  return options;
}
} // namespace

QImage MainWindow::renderForExport(const QtOpenGL::RenderOptions& options)
{
  QString error;
  QImage image = renderToImage(options, &error);
  if (image.isNull()) {
    warnUser(Severity::Warning, tr("Avogadro"),
             tr("Cannot render the image: %1").arg(error));
  }
  return image;
}

bool MainWindow::exportGraphics(QString fileName)
{
  // No dialog: the view size with a transparent background.
  return exportGraphics(fileName, transparentViewOptions());
}

bool MainWindow::exportGraphics(QString fileName,
                                const QtOpenGL::RenderOptions& options)
{
  if (fileName.isEmpty())
    return false;
  if (QFileInfo(fileName).suffix().isEmpty())
    fileName += ".png";

  const QImage exportImage = renderForExport(options);
  if (exportImage.isNull())
    return false;

  if (!exportImage.save(fileName)) {
    warnUser(Severity::Warning, tr("Avogadro"),
             tr("Cannot save file %1.").arg(fileName));
    return false;
  }
  return true;
}

void MainWindow::copyGraphics()
{
  const QImage exportImage = renderForExport(transparentViewOptions());
  if (!exportImage.isNull())
    QApplication::clipboard()->setImage(exportImage);
}

void MainWindow::reassignCustomElements()
{
  if (m_molecule && m_molecule->hasCustomElements())
    CustomElementDialog::resolve(this, *m_molecule);
}

void MainWindow::openRecentFile()
{
  if (!saveFileIfNeeded())
    return;

  auto* action = qobject_cast<QAction*>(sender());
  if (action) {
    QString fileName = action->data().toString();

    const FileFormat* format =
      FileFormatDialog::findFileFormat(this, tr("Select file reader"), fileName,
                                       FileFormat::File | FileFormat::Read);

    if (!openFile(fileName, format ? format->newInstance() : nullptr)) {
      warnUser(Severity::Information, tr("Cannot open file"),
               tr("Can't open supplied file %1").arg(fileName));
    }
  }
}

void MainWindow::updateRecentFiles()
{
  m_recentFiles.removeDuplicates();
  while (m_recentFiles.size() > 10)
    m_recentFiles.removeLast();

  int i = 0;
  foreach (const QString& file, m_recentFiles) {
    QFileInfo fileInfo(file);
    QAction* recentFile = m_actionRecentFiles[i++];
    recentFile->setText(fileInfo.fileName());
    recentFile->setData(file);
    recentFile->setVisible(true);
    recentFile->setEnabled(true);
  }
  for (; i < 10; ++i)
    m_actionRecentFiles[i]->setVisible(false);
}

bool MainWindow::saveFile(bool async)
{
  QObject* molObj = m_moleculeModel->activeMolecule();

  if (!molObj)
    return false;

  auto* mol = qobject_cast<Molecule*>(molObj);
  if (!mol) {
    auto* rwMol = qobject_cast<RWMolecule*>(molObj);
    if (!rwMol)
      return false;
    return saveFileAs(async);
  }

  // get the camera modelView and projection to save it
  if (auto* glWidget =
        qobject_cast<QtOpenGL::GLWidget*>(m_multiViewWidget->activeWidget())) {

    auto affine = glWidget->renderer().camera().modelView();
    MatrixX m = affine.matrix().cast<double>();
    Core::Variant modelView(m);
    mol->setData("modelView", modelView);

    affine = glWidget->renderer().camera().projection();
    m = affine.matrix().cast<double>();
    Core::Variant projection(m);
    mol->setData("projection", projection);
  }

  if (!mol->hasData("fileName"))
    return saveFileAs(async);

  string fileName = mol->data("fileName").toString();
  QString extension = chemicalSuffix(QString::fromStdString(fileName));

  if (extension.isEmpty()) {
    fileName = withChemicalExtension(QString::fromStdString(fileName), "cjson")
                 .toStdString();
    extension = QLatin1String("cjson");
  }

  // Was the original format standard, or imported?
  if (extension == QLatin1String("cml")) {
    if (!confirmDropHiddenAtoms("cml"))
      return false;
    return saveFileAs(QString::fromStdString(fileName), new Io::CmlFormat,
                      async);
  } else if (extension == QLatin1String("cjson")) {
    return saveFileAs(QString::fromStdString(fileName), new Io::CjsonFormat,
                      async);
  }

  // is the imported format writable?
  bool writable =
    !FileFormatManager::instance()
       .fileFormatsFromFileExtension(extension.toStdString(),
                                     FileFormat::File | FileFormat::Read)
       .empty();
  if (writable) {
    // Warn the user that the format may lose data.
    QMessageBox box(this);
    box.setModal(true);
    box.setWindowTitle(tr("Avogadro"));
    box.setText(tr("This file was imported from a non-standard format which "
                   "may not be able to write all of the information in the "
                   "molecule.\n\nWould you like to export to the current "
                   "format, or save in a standard format?"));
    QPushButton* saveButton(box.addButton(QMessageBox::Save));
    QPushButton* cancelButton(box.addButton(QMessageBox::Cancel));
    QPushButton* exportButton(
      box.addButton(tr("Export"), QMessageBox::DestructiveRole));
    box.setDefaultButton(saveButton);
    box.exec();
    if (box.clickedButton() == saveButton)
      return saveFileAs(async);
    else if (box.clickedButton() == cancelButton)
      return false;
    else if (box.clickedButton() == exportButton) {
      if (!confirmDropHiddenAtoms(extension.toStdString()))
        return false;
      return exportFile(QString::fromStdString(fileName),
                        async); // save in current format
    }
  }

  // Otherwise, prompt for a new valid format.
  return saveFileAs(async);
}

bool MainWindow::saveFileAs(bool async)
{
  QString filter(QString("%1 (*.cjson);;%2 (*.cml)")
                   .arg(tr("Chemical JSON"))
                   .arg(tr("Chemical Markup Language")));

  QSettings settings;
  QString dir = settings.value("MainWindow/lastSaveDir").toString();

  QFileDialog saveDialog(this, tr("Save chemical file"), dir, filter);
  saveDialog.setAcceptMode(QFileDialog::AcceptSave);
  bool ok = saveDialog.exec();
  if (!ok || saveDialog.selectedFiles().isEmpty()) // user cancel
    return false;

  QString fileName = saveDialog.selectedFiles().first();

  if (fileName.isEmpty()) // user cancel
    return false;

  QFileInfo info(fileName);
  dir = info.absoluteDir().absolutePath();
  settings.setValue("MainWindow/lastSaveDir", dir);

  // Use manually entered extension if present, ignoring any compression
  // suffix so that "molecule.cjson.gz" is recognised as CJSON.
  QString extension = chemicalSuffix(fileName);
  // Otherwise, get extension from selected filter
  if (extension.isEmpty()) {
    QString filter = saveDialog.selectedNameFilter();
    if (filter.contains("(*.cml)", Qt::CaseSensitive))
      extension = "cml";
    else
      extension = "cjson";

    fileName = withChemicalExtension(fileName, extension);
  }

  // Create one of our writers to save the file:
  FileFormat* writer = nullptr;
  if (extension == "cjson" || extension.isEmpty())
    writer = new Io::CjsonFormat;
  else if (extension == "cml")
    writer = new Io::CmlFormat;

  if (writer && !confirmDropHiddenAtoms(writer->identifier())) {
    delete writer;
    return false;
  }

  return saveFileAs(fileName, writer, async);
}

bool MainWindow::exportFile(bool async)
{
  QSettings settings;
  QString dir = settings.value("MainWindow/lastSaveDir").toString();

  FileFormatDialog::FormatFilePair reply =
    QtGui::FileFormatDialog::fileToWrite(this, tr("Export Molecule"), dir);

  if (reply.first == nullptr) // user cancel
    return false;

  dir = QFileInfo(reply.second).absoluteDir().absolutePath();
  settings.setValue("MainWindow/lastSaveDir", dir);

  if (!confirmDropHiddenAtoms(reply.first->identifier()))
    return false;

  return saveFileAs(reply.second, reply.first->newInstance(), async);
}

bool MainWindow::confirmDropHiddenAtoms(const std::string& format)
{
  if (isNativeFormat(format))
    return true;

  auto* mol = qobject_cast<Molecule*>(m_moleculeModel->activeMolecule());
  if (!mol || !hasHiddenAtoms(*mol))
    return true;

  QMessageBox box(this);
  box.setIcon(QMessageBox::Warning);
  box.setModal(true);
  box.setWindowTitle(tr("Avogadro"));
  box.setText(tr("Atoms on hidden layers will not be saved in this format."));
  box.setInformativeText(
    tr("Only Chemical JSON (.cjson) keeps hidden layers. Show the layers "
       "first to include their atoms, or save as Chemical JSON."));
  box.setStandardButtons(QMessageBox::Save | QMessageBox::Cancel);
  box.setDefaultButton(QMessageBox::Cancel);
  return box.exec() == QMessageBox::Save;
}

bool MainWindow::exportFile(const QString& fileName, bool async, quint64 token)
{
  if (fileName.isEmpty()) {
    return false;
  }

  // A background write is already in flight. Its completion token would be
  // overwritten below, so refuse the request rather than misreport which
  // export finished. Checked here as well as in saveFileAs() so the token is
  // never clobbered before that check runs.
  if (m_fileWriteThread != nullptr) {
    return false;
  }

  // Create one of our writers to save the file:
  FileFormat* writer = nullptr;

  std::vector<const FileFormat*> writers =
    Io::FileFormatManager::instance().fileFormatsFromFileExtension(
      chemicalSuffix(fileName).toStdString(),
      FileFormat::File | FileFormat::Write);

  if (!writers.empty()) {
    writer = writers[0]->newInstance();
    // Remember the token so backgroundWriterFinished() can report back once
    // the write completes, the same way a plugin command does. Only takes
    // effect for an async write; harmless otherwise since it is cleared
    // there before it could be read again.
    m_pendingExportToken = token;
    const bool started = saveFileAs(fileName, writer, async);
    // A refused write never reaches backgroundWriterFinished(), which is the
    // only other place the token is cleared.
    if (!started && m_fileWriteThread == nullptr)
      m_pendingExportToken = 0;
    return started;
  }

  return false;
}

std::string MainWindow::exportString(const std::string& format)
{
  std::string output;
  auto* mol = qobject_cast<Molecule*>(m_moleculeModel->activeMolecule());
  if (!mol)
    return output;

  // Hidden atoms only go to the native format.
  std::unique_ptr<Core::Molecule> visible;
  const Core::Molecule* toWrite = mol;
  if (!isNativeFormat(format) && hasHiddenAtoms(*mol)) {
    visible = copyWithoutHiddenAtoms(*mol);
    toWrite = visible.get();
  }
  Io::FileFormatManager::instance().writeString(*toWrite, output, format);

  return output;
}

bool MainWindow::saveFileAs(const QString& fileName, Io::FileFormat* writer,
                            bool async)
{
  if (fileName.isEmpty() || writer == nullptr) {
    delete writer;
    return false;
  }

  QString ident = QString::fromStdString(writer->identifier());

  // Figure out what molecule willl be saved, perform conversion if necessary.
  // Resolved before anything is allocated below: BackgroundFileFormat takes
  // ownership of the writer, so bailing out after it is constructed would
  // both double delete the writer and leave the write state half set up.
  auto* mol = qobject_cast<Molecule*>(m_moleculeModel->activeMolecule());

  if (!mol) {
    delete writer;
    return false;
  }

  // Only one write can be in flight: m_threadedWriter, m_writeProgressDialog
  // and m_pendingExportToken are all single-slot state, so starting a second
  // one now would strand the running thread and report its result against the
  // wrong request. backgroundWriterFinished() clears the thread when it is
  // done, so this only rejects genuinely concurrent writes.
  if (m_fileWriteThread != nullptr) {
    delete writer;
    return false;
  }

  // Initialize out writer.
  m_fileWriteThread = new QThread(this);
  m_threadedWriter = new BackgroundFileFormat(writer);

  // get the camera modelView and projection to save it
  if (auto* glWidget =
        qobject_cast<QtOpenGL::GLWidget*>(m_multiViewWidget->activeWidget())) {

    auto affine = glWidget->renderer().camera().modelView();
    MatrixX m = affine.matrix().cast<double>();
    Core::Variant modelView(m);
    mol->setData("modelView", modelView);

    affine = glWidget->renderer().camera().projection();
    m = affine.matrix().cast<double>();
    Core::Variant projection(m);
    mol->setData("projection", projection);
  }

  // Write a copy, so that an edit made while the write runs is not in the file,
  // and closing the document does not affect it. The copy shares its data with
  // the molecule until either one changes.
  // Hidden atoms only go to the native format, which stores the layers.
  if (!isNativeFormat(ident.toStdString()) && hasHiddenAtoms(*mol))
    m_threadedWriter->setMoleculeToWrite(copyWithoutHiddenAtoms(*mol));
  else
    m_threadedWriter->setMoleculeToWrite(
      std::make_unique<Core::Molecule>(*mol));
  SavedState::of(mol)->beginWrite();

  // Prepare the background thread to write the selected file.
  m_threadedWriter->moveToThread(m_fileWriteThread);
  m_threadedWriter->setMolecule(mol);
  m_moleculeBeingSaved = mol;
  m_threadedWriter->setFileName(fileName);

  // Setup a progress dialog in case file loading is slow
  m_writeProgressDialog = new QProgressDialog(this);
  m_writeProgressDialog->setRange(0, 0);
  m_writeProgressDialog->setValue(0);
  m_writeProgressDialog->setMinimumDuration(750);
  m_writeProgressDialog->setWindowTitle(tr("Saving File in Progress…"));
  m_writeProgressDialog->setLabelText(
    tr("Saving file “%1”\nwith “%2”", "%1 = file name, %2 = format")
      .arg(fileName)
      .arg(ident));
  /// @todo Add API to abort file ops
  m_writeProgressDialog->setCancelButton(nullptr);
  connect(m_fileWriteThread, &QThread::started, m_threadedWriter,
          &BackgroundFileFormat::write);
  // Direct, so that the thread stops even if this one no longer handles events.
  connect(m_threadedWriter, &BackgroundFileFormat::finished, m_fileWriteThread,
          &QThread::quit, Qt::DirectConnection);

  // Start the file operation
  m_writeProgressDialog->show();
  if (async) {
    connect(m_fileWriteThread, &QThread::finished, this,
            &MainWindow::backgroundWriterFinished);
    m_fileWriteThread->start();
    return true;
  } else {
    QEventLoop loop;
    connect(m_fileWriteThread, &QThread::finished, &loop, &QEventLoop::quit);
    m_fileWriteThread->start();
    loop.exec();
    // Quitting the application ends the loop early.
    m_fileWriteThread->wait();
    return backgroundWriterFinished();
  }
}

void MainWindow::setActiveTool(QString toolName)
{
  if (auto* glWidget =
        qobject_cast<GLWidget*>(m_multiViewWidget->activeWidget())) {
    foreach (ToolPlugin* toolPlugin, glWidget->tools()) {
      if (toolPlugin->objectName() == toolName) {
        toolPlugin->activateAction()->triggered();
        glWidget->setActiveTool(toolPlugin);

        // update the settings widget
        m_toolDock->setWidget(toolPlugin->toolWidget());
        m_toolDock->setWindowTitle(toolPlugin->activateAction()->text());
      }
    }
    glWidget->setFocus();
    // Triggering the tool's action above may also reach toolActivated(); the
    // registry ignores a repeated report of the same tool.
    m_targets->activeToolChanged();
  }

  if (!toolName.isEmpty()) {
    // check view tools
    foreach (QAction* action, m_toolToolBar->actions()) {
      if (action->data().toString() == toolName)
        action->setChecked(true);
      else
        action->setChecked(false);
    }
  }
}

void MainWindow::setActiveDisplayTypes(QStringList displayTypes)
{
  auto* glWidget = qobject_cast<GLWidget*>(m_multiViewWidget->activeWidget());
  if (!glWidget)
    return;
  ScenePluginModel* scenePluginModel = &glWidget->sceneModel();

  //  foreach (ScenePlugin* scene, scenePluginModel->scenePlugins())
  //    scene->setEnabled(false);
  foreach (ScenePlugin* scene, scenePluginModel->scenePlugins())
    foreach (const QString& name, displayTypes) {
      if (scene->objectName() == name)
        scene->setEnabled(true);
      if (scene->name() == name)
        scene->setEnabled(true);
    }

  glWidget->updateScene();
}

void MainWindow::setDisabledDisplayTypes(QStringList displayTypes)
{
  auto* glWidget = qobject_cast<GLWidget*>(m_multiViewWidget->activeWidget());
  if (!glWidget)
    return;
  ScenePluginModel* scenePluginModel = &glWidget->sceneModel();

  foreach (ScenePlugin* scene, scenePluginModel->scenePlugins())
    foreach (const QString& name, displayTypes)
      if (scene->objectName() == name)
        scene->setEnabled(false);

  glWidget->updateScene();
}

void MainWindow::undoEdit()
{
  if (m_molecule) {
    SavedState::of(m_molecule)->settle();
    m_molecule->undoMolecule()->undoStack().undo();
    m_molecule->emitChanged(Molecule::Atoms | Molecule::Added);
    m_layerModel->updateRows();
    activeMoleculeEdited();
    markCleanIfSaved();
  }
}

void MainWindow::redoEdit()
{
  if (m_molecule) {
    SavedState::of(m_molecule)->settle();
    m_molecule->undoMolecule()->undoStack().redo();
    m_molecule->emitChanged(Molecule::Atoms | Molecule::Added);
    m_layerModel->updateRows();
    activeMoleculeEdited();
    markCleanIfSaved();
  }
}

void MainWindow::markCleanIfSaved()
{
  // Anywhere else on the stack, the changed() that undoEdit() and redoEdit()
  // emit has already marked the document modified.
  if (!SavedState::of(m_molecule)->isCurrent())
    return;
  // A recovered document has no saved state to return to: it stays modified
  // and keeps its autosave.
  if (m_molecule->property(recoveredProperty).toBool())
    return;
  // The file is being replaced: whether it still matches is not known until
  // the write finishes.
  if (m_fileWriteThread != nullptr)
    return;

  markMoleculeClean();
  removeAutosave(m_molecule);
}

void MainWindow::activeMoleculeEdited()
{
  if (!m_undo || !m_redo)
    return;
  if (m_molecule) {
    if (m_molecule->undoMolecule()->undoStack().canUndo()) {
      m_undo->setEnabled(true);
      m_undo->setText(
        tr("&Undo %1").arg(m_molecule->undoMolecule()->undoStack().undoText()));
    } else {
      m_undo->setEnabled(false);
      m_undo->setText(tr("&Undo"));
    }
    if (m_molecule->undoMolecule()->undoStack().canRedo()) {
      m_redo->setEnabled(true);
      m_redo->setText(
        tr("&Redo %1").arg(m_molecule->undoMolecule()->undoStack().redoText()));
    } else {
      m_redo->setEnabled(false);
      m_redo->setText(tr("&Redo"));
    }
  } else {
    m_undo->setEnabled(false);
    m_redo->setEnabled(false);
  }
}

void MainWindow::setBackgroundColor()
{
  auto* glWidget = qobject_cast<GLWidget*>(m_multiViewWidget->activeWidget());
  if (!glWidget)
    return;
  Rendering::Scene* scene = &glWidget->renderer().scene();
  Rendering::SolidPipeline* pipeline = &glWidget->renderer().solidPipeline();
  Vector4ub cColor = scene->backgroundColor();
  QColor qtColor(cColor[0], cColor[1], cColor[2], cColor[3]);
  QColor color = QColorDialog::getColor(qtColor, this);
  if (color.isValid()) {
    cColor[0] = static_cast<unsigned char>(color.red());
    cColor[1] = static_cast<unsigned char>(color.green());
    cColor[2] = static_cast<unsigned char>(color.blue());
    cColor[3] = static_cast<unsigned char>(color.alpha());
    scene->setBackgroundColor(cColor);
    pipeline->setBackgroundColor(cColor);
    glWidget->update();

    QSettings settings;
    settings.setValue("backgroundColor", color);
  }
}

void MainWindow::setRenderingSettings()
{
  Rendering::SolidPipeline* pipeline(nullptr);
  GLWidget* glWidget(nullptr);
  if ((glWidget = qobject_cast<GLWidget*>(m_multiViewWidget->activeWidget())))
    pipeline = &glWidget->renderer().solidPipeline();
  if (pipeline) {
    RenderingDialog dialog(this, *pipeline);
    dialog.exec();
    QSettings settings;
    settings.setValue("MainWindow/ao_enabled", pipeline->getAoEnabled());
    settings.setValue("MainWindow/ao_strength", pipeline->getAoStrength());
    settings.setValue("MainWindow/dof_enabled", pipeline->getDofEnabled());
    settings.setValue("MainWindow/fog_enabled", pipeline->getFogEnabled());
    settings.setValue("MainWindow/ed_enabled", pipeline->getEdEnabled());
    settings.setValue("MainWindow/ed_strength", pipeline->getEdStrength());
  }
}

void MainWindow::setProjectionPerspective()
{
  Rendering::GLRenderer* renderer(nullptr);
  GLWidget* glWidget(nullptr);
  if ((glWidget = qobject_cast<GLWidget*>(m_multiViewWidget->activeWidget())))
    renderer = &glWidget->renderer();
  if (renderer) {
    renderer->camera().setProjectionType(Rendering::Perspective);
    if (glWidget)
      glWidget->update();
  }
}

void MainWindow::setProjectionOrthographic()
{
  Rendering::GLRenderer* renderer(nullptr);
  GLWidget* glWidget(nullptr);
  if ((glWidget = qobject_cast<GLWidget*>(m_multiViewWidget->activeWidget())))
    renderer = &glWidget->renderer();
  if (renderer) {
    renderer->camera().setProjectionType(Rendering::Orthographic);
    if (glWidget)
      glWidget->update();
  }
}

#ifdef QTTESTING
void MainWindow::record()
{
  QFileDialog::Options options = QFileDialog::DontUseNativeDialog;
  QString fileName = QFileDialog::getSaveFileName(
    this, "Test file name", QString(), "XML Files (*.xml)", nullptr, options);
  if (!fileName.isEmpty())
    m_testUtility->recordTests(fileName);
}

void MainWindow::play()
{
  QFileDialog::Options options = QFileDialog::DontUseNativeDialog;
  QString fileName = QFileDialog::getOpenFileName(
    this, "Test file name", QString(), "XML Files (*.xml)", nullptr, options);
  if (!fileName.isEmpty())
    m_testUtility->playTests(fileName);
}

void MainWindow::playTest()
{
  if (!m_testFile.isEmpty()) {
    m_testUtility->playTests(m_testFile);
    if (m_testExit)
      close();
  }
}

void MainWindow::popup()
{
  QDialog dialog;
  QHBoxLayout* hbox = new QHBoxLayout(&dialog);
  QPushButton button("Click to Close", &dialog);
  hbox->addWidget(&button);
  QObject::connect(&button, SIGNAL(clicked()), &dialog, SLOT(accept()));
  dialog.exec();
}
#endif

void MainWindow::buildMenu()
{
#ifdef QTTESTING
  QStringList testingPath;
  testingPath << tr("&Testing");
  QAction* actionRecord = new QAction(this);
  actionRecord->setText(tr("&Record Test…"));
  m_menuBuilder->addAction(testingPath, actionRecord, 10);
  QAction* actionPlay = new QAction(this);
  actionPlay->setText(tr("&Play Test…"));
  m_menuBuilder->addAction(testingPath, actionPlay, 5);

  connect(actionRecord, SIGNAL(triggered()), SLOT(record()));
  connect(actionPlay, SIGNAL(triggered()), SLOT(play()));
  m_testExit = true;
#endif

  QStringList path;
  path << tr("&File");
  // New
  auto* action = new QAction(tr("&New"), this);
  // The object name matches the action of the same name in mainwindow.ui. The
  // registry name is what a tutorial uses ("action:new").
  action->setObjectName(QStringLiteral("actionNew"));
  m_targets->addAction(QStringLiteral("new"), action);
  action->setShortcut(QKeySequence::New);
#if QT_VERSION >= QT_VERSION_CHECK(6, 7, 0)
  action->setIcon(QIcon::fromTheme(QIcon::ThemeIcon::DocumentNew));
#else
  action->setIcon(QIcon::fromTheme("document-new"));
#endif
  m_menuBuilder->addAction(path, action, 999);
  m_fileToolBar->addAction(action);
  connect(action, &QAction::triggered, this, &MainWindow::newMolecule);
  // Open
  action = new QAction(tr("&Open…"), this);
  action->setObjectName(QStringLiteral("actionOpen"));
  m_targets->addAction(QStringLiteral("open"), action);
  action->setShortcut(QKeySequence::Open);
#if QT_VERSION >= QT_VERSION_CHECK(6, 7, 0)
  action->setIcon(QIcon::fromTheme(QIcon::ThemeIcon::DocumentOpen));
#else
  action->setIcon(QIcon::fromTheme("document-open"));
#endif
  m_menuBuilder->addAction(path, action, 998);
  m_fileToolBar->addAction(action);
  connect(action, &QAction::triggered, this, &MainWindow::importFile);

  // close current molecule
  action = new QAction(tr("&Close"), this);
  action->setShortcut(QKeySequence::Close);
  action->setIcon(QIcon::fromTheme("document-close"));
  m_menuBuilder->addAction(path, action, 981);
  m_fileToolBar->addAction(action);
  connect(action, &QAction::triggered, this, &MainWindow::closeActiveMolecule);

  // Separator (after open recent)
  action = new QAction("", this);
  action->setSeparator(true);
  m_menuBuilder->addAction(path, action, 980);

  // Save
  action = new QAction(tr("&Save"), this);
  action->setShortcut(QKeySequence::Save);
#if QT_VERSION >= QT_VERSION_CHECK(6, 7, 0)
  action->setIcon(QIcon::fromTheme(QIcon::ThemeIcon::DocumentSave));
#else
  action->setIcon(QIcon::fromTheme("document-save"));
#endif
  m_menuBuilder->addAction(path, action, 965);
  m_fileToolBar->addAction(action);
  connect(action, &QAction::triggered, this, &MainWindow::saveFile);

  // Save As
  action = new QAction(tr("Save &As…"), this);
  action->setShortcut(QKeySequence::SaveAs);
#if QT_VERSION >= QT_VERSION_CHECK(6, 7, 0)
  action->setIcon(QIcon::fromTheme(QIcon::ThemeIcon::DocumentSaveAs));
#else
  action->setIcon(QIcon::fromTheme("document-save-as"));
#endif
  m_menuBuilder->addAction(path, action, 960);
  m_fileToolBar->addAction(action);
  connect(action, SIGNAL(triggered()), SLOT(saveFileAs()));

  // Export action for menu
  QStringList exportPath = path;
  exportPath << tr("&Export");
  action = new QAction(tr("&Molecule…"), this);
  m_menuBuilder->addAction(exportPath, action, 110);
#ifndef Q_OS_MAC
  action->setIcon(QIcon::fromTheme("document-export"));
#endif
  connect(action, SIGNAL(triggered()), this, SLOT(exportFile()));
  // Export action for toolbar with more clear name
  action = new QAction(tr("Export Molecule…"), this);
  m_fileToolBar->addAction(action);
#ifndef Q_OS_MAC
  action->setIcon(QIcon::fromTheme("document-export"));
#endif
  connect(action, SIGNAL(triggered()), this, SLOT(exportFile()));
  // Export graphics
  action = new QAction(tr("&Graphics…"), this);
  m_menuBuilder->addAction(exportPath, action, 100);
#ifndef Q_OS_MAC
  action->setIcon(QIcon::fromTheme("document-export"));
#endif
  connect(action, SIGNAL(triggered()), this, SLOT(exportGraphics()));
  // also add to the toolbar
  action = new QAction(tr("Export Graphics…"), this);
  m_fileToolBar->addAction(action);
#ifndef Q_OS_MAC
  action->setIcon(QIcon::fromTheme("document-export"));
#endif
  connect(action, SIGNAL(triggered()), this, SLOT(exportGraphics()));

  // Quit
  action = new QAction(tr("&Quit"), this);
  action->setShortcut(QKeySequence::Quit);
#ifndef Q_OS_MAC
  action->setIcon(QIcon::fromTheme("application-exit"));
#endif
  m_menuBuilder->addAction(path, action, -200);
  connect(action, &QAction::triggered, this, &QWidget::close);

  // open recent 995 - 985
  // Populate the recent file actions list.
  path << tr("Open Recent");
  // TODO: Check if files exist and if we actually have 10 items
  for (int i = 0; i < 10; ++i) {
    action = new QAction(QString::number(i), this);
    m_actionRecentFiles.push_back(action);
#if QT_VERSION >= QT_VERSION_CHECK(6, 7, 0)
    action->setIcon(QIcon::fromTheme(QIcon::ThemeIcon::DocumentOpenRecent));
#else
    action->setIcon(QIcon::fromTheme("document-open-recent"));
#endif
    action->setVisible(false);
    m_menuBuilder->addAction(path, action, 995 - i);
    connect(action, &QAction::triggered, this, &MainWindow::openRecentFile);
  }
  m_actionRecentFiles[0]->setText(tr("No recent files"));
  m_actionRecentFiles[0]->setVisible(true);
  m_actionRecentFiles[0]->setEnabled(false);

  // Undo/redo
  QStringList editPath;
  editPath << tr("&Edit");
  m_undo = new QAction(tr("&Undo"), this);
#if QT_VERSION >= QT_VERSION_CHECK(6, 7, 0)
  m_undo->setIcon(QIcon::fromTheme(QIcon::ThemeIcon::EditUndo));
#else
  m_undo->setIcon(QIcon::fromTheme("edit-undo"));
#endif
  m_undo->setShortcut(QKeySequence::Undo);

  m_redo = new QAction(tr("&Redo"), this);
#if QT_VERSION >= QT_VERSION_CHECK(6, 7, 0)
  m_redo->setIcon(QIcon::fromTheme(QIcon::ThemeIcon::EditRedo));
#else
  m_redo->setIcon(QIcon::fromTheme("edit-redo"));
#endif
  m_redo->setShortcut(QKeySequence::Redo);

  m_copyImage = new QAction(tr("&Copy Graphics"), this);
#ifndef Q_OS_MAC
  m_copyImage->setIcon(QIcon::fromTheme("edit-copy"));
#endif
  m_copyImage->setShortcut(tr("Ctrl+Alt+C"));

  m_undo->setEnabled(false);
  m_redo->setEnabled(false);
  connect(m_undo, &QAction::triggered, this, &MainWindow::undoEdit);
  connect(m_redo, &QAction::triggered, this, &MainWindow::redoEdit);
  connect(m_copyImage, &QAction::triggered, this, &MainWindow::copyGraphics);
  m_menuBuilder->addAction(editPath, m_undo, 999);
  m_menuBuilder->addAction(editPath, m_redo, 990);
  m_menuBuilder->addAction(editPath, m_copyImage, 530);

  // View menu
  QStringList viewPath;
  viewPath << tr("&View");
  action = new QAction(tr("Set Background Color…"), this);
  m_menuBuilder->addAction(viewPath, action, 100);
  connect(action, &QAction::triggered, this, &MainWindow::setBackgroundColor);

  action = new QAction(tr("Rendering…"), this);
  m_menuBuilder->addAction(viewPath, action, 100);
  connect(action, &QAction::triggered, this, &MainWindow::setRenderingSettings);

  // set default projection
  QSettings settings;
  bool perspective = settings.value("MainWindow/perspective", true).toBool();

  viewPath << tr("Projection");
  m_viewPerspective = new QAction(tr("Perspective"), this);
  m_viewPerspective->setCheckable(true);
  m_viewPerspective->setChecked(perspective);
  m_menuBuilder->addAction(viewPath, m_viewPerspective, 10);
  connect(m_viewPerspective, &QAction::triggered, this,
          &MainWindow::setProjectionPerspective);

  m_viewOrthographic = new QAction(tr("Orthographic"), this);
  m_viewOrthographic->setCheckable(true);
  m_viewOrthographic->setChecked(!perspective);
  m_menuBuilder->addAction(viewPath, m_viewOrthographic, 10);
  connect(m_viewOrthographic, &QAction::triggered, this,
          &MainWindow::setProjectionOrthographic);

  connect(m_viewPerspective, &QAction::triggered, m_viewOrthographic,
          &QAction::toggle);
  connect(m_viewOrthographic, &QAction::triggered, m_viewPerspective,
          &QAction::toggle);

  if (perspective)
    setProjectionPerspective();
  else
    setProjectionOrthographic();

  // Periodic table.
  QStringList extensionsPath;
  extensionsPath << tr("&Extensions");

  action = new QAction(tr("User Interface Language…"), this);
  m_menuBuilder->addAction(extensionsPath, action, 100);
  connect(action, &QAction::triggered, this, &MainWindow::showLanguageDialog);

  action = new QAction(tr("&Periodic Table…"), this);
  m_menuBuilder->addAction(extensionsPath, action, 0);
  auto* periodicTable = new QtGui::PeriodicTableView(this);
  connect(action, &QAction::triggered, periodicTable, &QWidget::show);

  QStringList helpPath;
  helpPath << tr("&Help");
  auto* about = new QAction(tr("&About"), this);
  about->setIcon(QIcon::fromTheme("help-about"));
  m_menuBuilder->addAction(helpPath, about, 500);
  connect(about, &QAction::triggered, this, &MainWindow::showAboutDialog);

  auto* forum = new QAction(tr("&Discussion Forum"), this);
  m_menuBuilder->addAction(helpPath, forum, 200);
  connect(forum, &QAction::triggered, this, &MainWindow::openForum);

  auto* website = new QAction(tr("&Avogadro Website"), this);
  m_menuBuilder->addAction(helpPath, website, 40);
  connect(website, &QAction::triggered, this, &MainWindow::openWebsite);

  auto* bug = new QAction(tr("&Report a Bug"), this);
  m_menuBuilder->addAction(helpPath, bug, 20);
  connect(bug, &QAction::triggered, this, &MainWindow::openBugReport);

  // Only present on the diagnostic build, which is the only one that has
  // anything to report.
  if (CrashReporter::isAvailable()) {
    auto* crashReporting = new QAction(tr("&Crash Reporting…"), this);
    m_menuBuilder->addAction(helpPath, crashReporting, 15);
    connect(crashReporting, &QAction::triggered, this,
            [this]() { CrashReporter::showSettingsDialog(this); });
  }

  auto* feature = new QAction(tr("&Suggest a Feature"), this);
  m_menuBuilder->addAction(helpPath, feature, 10);
  connect(feature, &QAction::triggered, this, &MainWindow::openFeatureRequest);

  // Now actually add all menu entries.
  m_menuBuilder->buildMenuBar(menuBar());
}

void MainWindow::autosaveDocument()
{
  if (!m_molecule || !m_moleculeDirty) {
    return; // No molecule loaded or no changes made since the last save.
  }

  const QString dirPath = autosaveDirPath();
  QDir autosaveDir(dirPath);
  if (!autosaveDir.exists()) {
    autosaveDir.mkpath(".");
  }

  // One name for the molecule's lifetime, so every autosave replaces the last.
  const QString autosaveFileName = autosaveNameFor(m_molecule);

  QString autosaveFilePath = dirPath + "/" + autosaveFileName;
  // Write to a side file and replace the autosave only once it is complete, so
  // a crash or failure mid-write never leaves a truncated autosave.
  const QString partialName = partialAutosaveName(autosaveFileName);
  const QString partialPath = dirPath + "/" + partialName;
  // Leftovers of an earlier interrupted write of this document (either form).
  QFile::remove(partialPath);
  QFile::remove(dirPath + "/" + otherAutosaveForm(partialName));

  // Use CJSON format for autosaving
  Io::CjsonFormat writer;
  // Cubes can reach hundreds of MB and are rewritten every interval; they can
  // be recomputed from the basis set, so leave them out of the autosave.
  // (Older libraries ignore the unknown option.)
  writer.setOptions(R"({"cubes": false})");
  bool saved = writer.writeFile(partialPath.toLocal8Bit().data(), *m_molecule);
  if (saved) {
    // Atomic replace (rename(2) on POSIX, MoveFileEx with replace on Windows).
    std::error_code ec;
    std::filesystem::rename(
      std::filesystem::path(partialPath.toStdU16String()),
      std::filesystem::path(autosaveFilePath.toStdU16String()), ec);
    saved = !ec;
  }
  if (!saved) {
    QFile::remove(partialPath);
    qWarning() << "Failed to autosave the document to" << autosaveFilePath;
  } else {
    qDebug() << "Document autosaved to" << autosaveFilePath;
    // Drop a leftover autosave of the same document in the other form.
    QFile::remove(dirPath + "/" + otherAutosaveForm(autosaveFileName));
  }
}

void MainWindow::buildMenu(QtGui::ExtensionPlugin* extension)
{
  foreach (QAction* action, extension->actions())
    m_menuBuilder->addAction(extension->menuPath(action), action);
}

// TODO: this would be a lovely C++11 lambda
bool ToolSort(const ToolPlugin* a, const ToolPlugin* b)
{
  return a->priority() < b->priority();
}

void MainWindow::showLanguageDialog()
{
  bool ok;
  int currentIndex = 0;
  m_translationList[0] = tr("System Language");

  QSettings settings;
  QString currentLanguage = settings.value("locale", "System").toString();
  if (currentLanguage != "System")
    currentIndex = m_localeCodes.indexOf(currentLanguage);

  QString item =
    QInputDialog::getItem(this, tr("Language"), tr("User Interface Language:"),
                          m_translationList, currentIndex, false, &ok);

  if (ok && !item.isEmpty()) {
    auto index = m_translationList.indexOf(item);
    if (index != -1) {
      setLocale(m_localeCodes[index]);
    }
  }
}

void MainWindow::buildTools()
{
  PluginManager* plugin = PluginManager::instance();

  // determine if need dark mode or light mode icons
  // e.g. https://www.qt.io/blog/dark-mode-on-windows-11-with-qt-6.5
  const bool darkMode = QtGui::colorTheme() == QtGui::ColorTheme::Dark;

  // Now the tool plugins need to be built/added.
  QList<ToolPluginFactory*> toolPluginFactories =
    plugin->pluginFactories<ToolPluginFactory>();
  foreach (ToolPluginFactory* factory, toolPluginFactories) {
    ToolPlugin* tool = factory->createInstance(QCoreApplication::instance());
    if (tool) {
      tool->setParent(this);
      tool->setIcon(darkMode);
      m_tools << tool;
    }
  }

  // sort them based on priority
  std::sort(m_tools.begin(), m_tools.end(), ToolSort);

  // exclusive group: clicking the active tool again won't uncheck it
  auto* toolGroup = new QActionGroup(m_toolToolBar);
  toolGroup->setExclusionPolicy(QActionGroup::ExclusionPolicy::Exclusive);

  int index = 1;
  foreach (ToolPlugin* toolPlugin, m_tools) {
#ifdef Q_OS_WIN
    qDebug() << " adding tool " << toolPlugin->objectName();
#endif
    // Add action to toolbar.
    toolPlugin->setParent(this);
    QAction* action = toolPlugin->activateAction();
    action->setParent(m_toolToolBar);
    action->setCheckable(true);
    // Ctrl+1 ... Ctrl+9, then Ctrl+0 for the tenth tool
    if (index <= 10)
      action->setShortcut(QKeySequence(QString("Ctrl+%1").arg(index % 10)));
    action->setData(toolPlugin->objectName());
    toolGroup->addAction(action);
    m_toolToolBar->addAction(action);

    // Becomes "tool:<short name>".
    m_targets->addTool(toolPlugin);

    connect(action, &QAction::triggered, this, &MainWindow::toolActivated);
    connect(toolPlugin, &ToolPlugin::registerCommand, this,
            &MainWindow::registerToolCommand);
    toolPlugin->registerCommands();

    ++index;
  }

  // add the fake tooltip method
  auto* filter = new ToolTipFilter(this);
  foreach (QToolButton* button, m_toolToolBar->findChildren<QToolButton*>()) {
    button->installEventFilter(filter);
  }
}

QString MainWindow::extensionToWildCard(const QString& extension)
{
  // This is a list of "extensions" returned by OB that are not actually
  // file extensions, but rather the full filename of the file. These
  // will be used as-is in the filter string, while others will be prepended
  // with "*.".
  static QStringList nonExtensions;
  if (nonExtensions.empty()) {
    nonExtensions << "POSCAR"  // VASP input geometry
                  << "CONTCAR" // VASP output geometry
                  << "HISTORY" // DL-POLY history file
                  << "CONFIG"  // DL-POLY config file
      ;
  }

  if (nonExtensions.contains(extension))
    return extension;
  return QString("*.%1").arg(extension);
}

QString MainWindow::generateFilterString(
  const std::vector<const Io::FileFormat*>& formats, bool addAllEntry)
{
  QString result;

  // Create a map that groups the file extensions by name:
  QMultiMap<QString, QString> formatMap;
  for (auto format : formats) {
    QString name(QString::fromStdString(format->name()));
    vector<string> exts = format->fileExtensions();
    for (auto eit = exts.begin(), eitEnd = exts.end(); eit != eitEnd; ++eit) {
      QString ext(QString::fromStdString(*eit));
      if (!formatMap.values(name).contains(ext)) {
        formatMap.insertMulti(name, ext);
      }
    }
  }

  // This holds all known extensions:
  QStringList allExtensions;

  foreach (const QString& desc, formatMap.uniqueKeys()) {
    QStringList extensions;
    foreach (QString extension, formatMap.values(desc))
      extensions << extensionToWildCard(extension);
    allExtensions << extensions;
    result += QString("%1 (%2);;").arg(desc, extensions.join(" "));
  }

  if (addAllEntry) {
    result.prepend(tr("All supported formats (%1);;All files (*);;")
                     .arg(allExtensions.join(" ")));
  }

  return result;
}

bool MainWindow::saveFileIfNeeded()
{
  if (m_moleculeDirty) {
    // We're using the property interface to QMessageBox, rather than
    // the static functions. This is more work, but gives us some nice
    // fine-grain control. This helps both on Windows and Mac
    // look more "native."
    QMessageBox msgBox(
      QMessageBox::Warning, tr("Avogadro"),
      tr("Do you want to save the changes to the document?"),
      QMessageBox::Save | QMessageBox::Discard | QMessageBox::Cancel, this);

    // On Mac, this will make a sheet relative to the window
    // Unfortunately, it also closes the window when the box disappears!
    // msgBox->setWindowModality(Qt::WindowModal);
    // second line of text
    msgBox.setInformativeText(
      tr("Your changes will be lost if you don't save them."));
    msgBox.setDefaultButton(QMessageBox::Save);

    // OK, now add shortcuts for save and discard
    msgBox.button(QMessageBox::Save)
      ->setShortcut(QKeySequence(tr("Ctrl+S", "Save")));
    msgBox.button(QMessageBox::Discard)
      ->setShortcut(QKeySequence(tr("Ctrl+D", "Discard")));

    int response = msgBox.exec();

    switch (static_cast<QMessageBox::StandardButton>(response)) {
      case QMessageBox::Save:
        // Synchronous save -- needed so that we don't lose changes if the
        // writer
        // fails:
        return saveFile(/*async=*/false);
      case QMessageBox::Discard:
        removeAutosave(m_molecule);
        markMoleculeClean();
        return true;
      default:
      case QMessageBox::Cancel:
        return false;
    }
  }

  return true;
}

void MainWindow::registerMoleQueue()
{
  /*
  // TODO - get MoleQueue working with Qt6
  #ifdef Avogadro_ENABLE_RPC
    MoleQueue::Client client;
    if (!client.connectToServer() || !client.isConnected())
      return;

    // Get all extensions;
    typedef std::vector<std::string> StringList;
    FileFormatManager& ffm = FileFormatManager::instance();
    StringList exts = ffm.fileExtensions(FileFormat::Read | FileFormat::File);

    // Create patterns list
    QList<QRegularExpression> patterns;
    for (auto it = exts.begin(), itEnd = exts.end(); it != itEnd; ++it) {
      patterns << QRegularExpression(
        QRegularExpression::wildcardToRegularExpression(
          extensionToWildCard(QString::fromStdString(*it))),
        QRegularExpression::CaseInsensitive);
    }

    // Register the executable:
    client.registerOpenWith("Avogadro2 (new)", qApp->applicationFilePath(),
                            patterns);

    client.registerOpenWith("Avogadro2 (running)", "avogadro", "openFile",
                            patterns);
  #endif // Avogadro_ENABLE_RPC
  */
}

void MainWindow::showAboutDialog()
{
  AboutDialog about(this);
  about.exec();
}

void MainWindow::openURL(const QString& url)
{
  QDesktopServices::openUrl(QUrl(url));
}

void MainWindow::checkUpdate()
{
  if (m_network == nullptr) {
    m_network = new QNetworkAccessManager(this);
    connect(m_network, SIGNAL(finished(QNetworkReply*)), this,
            SLOT(finishUpdateRequest(QNetworkReply*)));
  }

  m_network->get(
    QNetworkRequest(QUrl("https://api.github.com/repos/openchemistry/"
                         "avogadrolibs/releases/latest")));
}

void MainWindow::finishUpdateRequest(QNetworkReply* reply)
{
  if (!reply->isReadable()) {
    if (dialogsSkipped())
      qInfo("--skip-dialogs: skipped 'Network Download Failed' dialog "
            "(update check).");
    else
      QMessageBox::warning(this, tr("Network Download Failed"),
                           tr("Network timeout or other error."));
    reply->deleteLater();
    return;
  }

  auto replyData = reply->readAll();

  QJsonDocument releaseJson = QJsonDocument::fromJson(replyData);
  auto releaseObject = releaseJson.object();
  auto latestRelease = releaseObject["tag_name"].toString();

  QSettings settings;
  QString lastVersion =
    settings.value("currentVersion", AvogadroApp_VERSION).toString();
  // could be something like 1.97.0-36-gcd224f0

#ifndef NDEBUG
  qDebug() << " update comparing " << lastVersion << " to " << latestRelease;
#endif
  QStringList releaseComponents = latestRelease.split('.');
  QStringList lastComponents = lastVersion.split('.');
  QStringList currentComponents = QString(AvogadroApp_VERSION).split('.');

  if (releaseComponents.size() != 3 || lastComponents.size() != 3 ||
      currentComponents.size() != 3)
    // something is very wrong
    return;

  int lastMajor = lastComponents[0].toInt();
  int lastMinor = lastComponents[1].toInt();
  int lastPatch = lastComponents[2].toInt();
  int currentMajor = currentComponents[0].toInt();
  int currentMinor = currentComponents[1].toInt();
  int currentPatch = currentComponents[2].toInt();
  int releaseMajor = releaseComponents[0].toInt();
  int releaseMinor = releaseComponents[1].toInt();
  int releasePatch = releaseComponents[2].toInt();

  // okay, decide if we're using the version from settings
  // or the compiled version to determine if an update is available
  // e.g., if currentComponents is newer than last
  // we should save the current version in settings
  // and use that to see if there's an update

  if (currentMajor > lastMajor ||
      (currentMajor == lastMajor && currentMinor > lastMinor) ||
      (currentMajor == lastMajor && currentMinor == lastMinor &&
       currentPatch > lastPatch)) {
    settings.setValue("currentVersion", AvogadroApp_VERSION);
    settings.sync();
  }

  // Check if the saved version (from "Ignore") is already >= the latest
  // release. When the user clicks Ignore, we save latestRelease as
  // currentVersion, so on next launch lastVersion will match or exceed the
  // release.
  if (lastMajor > releaseMajor ||
      (lastMajor == releaseMajor && lastMinor > releaseMinor) ||
      (lastMajor == releaseMajor && lastMinor == releaseMinor &&
       lastPatch >= releasePatch)) {
#ifndef NDEBUG
    qDebug() << "saved version is newer than latest release (user ignored)";
#endif
    return;
  }

  // Check if the compiled version is already >= the latest release.
  if (currentMajor > releaseMajor ||
      (currentMajor == releaseMajor && currentMinor > releaseMinor) ||
      (currentMajor == releaseMajor && currentMinor == releaseMinor &&
       currentPatch >= releasePatch)) {
#ifndef NDEBUG
    qDebug() << "current version is newer than latest release";
#endif
    return;
  }

  if (dialogsSkipped()) {
    qInfo("--skip-dialogs: skipped 'Version Update' dialog (%s available); "
          "assuming 'Cancel'.",
          qPrintable(latestRelease));
    return;
  }

  // ask the user about fetching the latest release
  // download, skip, release notes, cancel
  // skip = save latestRelease in settings
  QString currentVersion = tr("Your version: %1").arg(AvogadroApp_VERSION);
  QString newVersion = tr("New version: %1").arg(latestRelease);
  QString text =
    tr("An update is available, do you want to download it now?\n");
  text += currentVersion + '\n' + newVersion;
  auto result = QMessageBox::information(this, tr("Version Update"), text,
                                         QMessageBox::Ok | QMessageBox::Ignore |
                                           QMessageBox::Cancel);

  if (result == QMessageBox::Cancel)
    return;

  if (result == QMessageBox::Ignore) {
    settings.setValue("currentVersion", latestRelease);
    return;
  }

  // get an update
#if defined(Q_OS_MAC)
  QString url = QString("https://github.com/OpenChemistry/avogadrolibs/"
                        "releases/download/%1/Avogadro2-%2-Darwin.dmg")
                  .arg(latestRelease)
                  .arg(latestRelease);
#elif defined(Q_OS_WIN)
  QString url = QString("https://github.com/OpenChemistry/avogadrolibs/"
                        "releases/download/%1/Avogadro2-%2-win64.exe")
                  .arg(latestRelease)
                  .arg(latestRelease);
#else
  QString url("https://github.com/OpenChemistry/avogadrolibs/releases/latest");
#endif
  openURL(url);
}

void MainWindow::openForum()
{
  openURL("https://discuss.avogadro.cc/");
}

void MainWindow::openWebsite()
{
  openURL("https://two.avogadro.cc/");
}

void MainWindow::openBugReport()
{
  openURL("https://github.com/OpenChemistry/avogadrolibs/issues/"
          "new?template=bug_report.md");
}

void MainWindow::openFeatureRequest()
{
  openURL("https://github.com/OpenChemistry/avogadrolibs/issues/"
          "new?template=feature_request.md");
}

void MainWindow::fileFormatsReady()
{
  auto* extension(qobject_cast<ExtensionPlugin*>(sender()));
  if (!extension)
    return;
  foreach (FileFormat* format, extension->fileFormats()) {
    if (!FileFormatManager::registerFormat(format)) {
      qWarning() << tr("Error while loading the “%1” file format.")
                      .arg(QString::fromStdString(format->identifier()));
      // Need to delete the format if the manager didn't take ownership:
      delete format;
    }
  }
  settlePluginFormats();
}

void MainWindow::settlePluginFormats()
{
  if (m_pluginFormatsSettled)
    return;
  m_pluginFormatsSettled = true;
  emit pluginFormatsReady();
  readQueuedFiles();
}

void MainWindow::readQueuedFiles()
{
  // backgroundReaderFinished() calls this again when the current read is done.
  while (m_fileReadThread == nullptr && !m_queuedFiles.empty()) {
    QString file = m_queuedFiles.takeFirst();
    const FileFormat* format = QtGui::FileFormatDialog::findFileFormat(
      this, tr("Select file format"), file, FileFormat::File | FileFormat::Read,
      "Avogadro:");

    if (!openFile(file, format ? format->newInstance() : nullptr)) {
      if (dialogsSkipped()) {
        qWarning("--skip-dialogs: skipped 'Cannot open file' dialog; "
                 "Avogadro cannot open '%s'.",
                 qPrintable(file));
      } else {
        QMessageBox::warning(this, tr("Cannot open file"),
                             tr("Avogadro cannot open"
                                " “%1”.")
                               .arg(file));
      }
    }
  }
}

void MainWindow::registerToolCommand(QString command, QString description)
{
  if (m_toolCommandMap.contains(command))
    return;

  m_commandDescriptionsMap.insert(command, description);

  // get the calling plugin
  auto* tool(qobject_cast<ToolPlugin*>(sender()));
  if (!tool)
    return;

  m_toolCommandMap.insert(command, tool->name());
}

void MainWindow::registerExtensionCommand(QString command, QString description)
{
  if (m_extensionCommandMap.contains(command))
    return;

  m_commandDescriptionsMap.insert(command, description);

  // get the calling plugin
  auto* extension(qobject_cast<ExtensionPlugin*>(sender()));
  if (!extension)
    return;

  m_extensionCommandMap.insert(command, extension);
}

QVariantList MainWindow::pluginCommands() const
{
  QVariantList commands;

  for (auto it = m_toolCommandMap.constBegin();
       it != m_toolCommandMap.constEnd(); ++it) {
    QVariantMap entry;
    entry["name"] = it.key();
    entry["description"] = m_commandDescriptionsMap.value(it.key());
    entry["kind"] = QStringLiteral("tool");
    entry["plugin"] = it.value();
    // Any plugin command may report itself as started and finish later, so
    // a caller has to be ready for a deferred reply from all of them.
    entry["async"] = true;
    commands.append(entry);
  }

  for (auto it = m_extensionCommandMap.constBegin();
       it != m_extensionCommandMap.constEnd(); ++it) {
    QVariantMap entry;
    entry["name"] = it.key();
    entry["description"] = m_commandDescriptionsMap.value(it.key());
    entry["kind"] = QStringLiteral("extension");
    entry["plugin"] = it.value() != nullptr ? it.value()->name() : QString();
    entry["async"] = true;
    commands.append(entry);
  }

  return commands;
}

void MainWindow::beginPluginCommand(QObject* plugin)
{
  m_currentCommandPlugin = plugin;
  m_currentCommandStarted = false;
  m_currentCommandEnded = false;
  m_currentCommandFailed = false;
  m_currentCommandMessage.clear();
  m_currentCommandResult.clear();
}

MainWindow::CommandStatus MainWindow::endPluginCommand(QObject* plugin,
                                                       bool claimed,
                                                       quint64 token,
                                                       QString* message,
                                                       QVariantMap* result)
{
  m_currentCommandPlugin = nullptr;

  if (message != nullptr)
    *message = m_currentCommandMessage;
  if (result != nullptr)
    *result = m_currentCommandResult;

  if (!claimed)
    return CommandStatus::NotHandled;
  if (m_currentCommandFailed)
    return CommandStatus::Failed;
  // A plugin that finished during the call, or never asked to be waited for,
  // is done. Anything else is still running.
  if (m_currentCommandEnded || !m_currentCommandStarted)
    return CommandStatus::Finished;

  m_inFlightCommands.insert(plugin, token);
  return CommandStatus::Started;
}

void MainWindow::pluginCommandStarted()
{
  if (sender() == m_currentCommandPlugin)
    m_currentCommandStarted = true;
}

void MainWindow::pluginCommandFinished(const QString& message,
                                       const QVariantMap& result)
{
  // Emitted from inside handleCommand(): the command never went asynchronous.
  if (sender() == m_currentCommandPlugin) {
    m_currentCommandEnded = true;
    m_currentCommandMessage = message;
    m_currentCommandResult = result;
    return;
  }

  // Otherwise this belongs to a command that is still running. Plugins emit
  // this for work the user started from the GUI as well, so only report it
  // when a script is actually waiting on this plugin.
  auto match = m_inFlightCommands.find(sender());
  if (match == m_inFlightCommands.end())
    return;

  const quint64 token = match.value();
  m_inFlightCommands.erase(match);
  emit commandCompleted(token, true, message, result);
}

void MainWindow::pluginCommandFailed(const QString& message)
{
  if (sender() == m_currentCommandPlugin) {
    m_currentCommandEnded = true;
    m_currentCommandFailed = true;
    m_currentCommandMessage = message;
    return;
  }

  auto match = m_inFlightCommands.find(sender());
  if (match == m_inFlightCommands.end())
    return;

  const quint64 token = match.value();
  m_inFlightCommands.erase(match);
  emit commandCompleted(token, false, message, QVariantMap());
}

void MainWindow::abandonCommand(quint64 token)
{
  for (auto it = m_inFlightCommands.begin(); it != m_inFlightCommands.end();
       ++it) {
    if (it.value() == token) {
      m_inFlightCommands.erase(it);
      return;
    }
  }
}

void MainWindow::disconnectCommandSignals()
{
  foreach (const QMetaObject::Connection& connection,
           m_pluginCommandConnections)
    disconnect(connection);

  m_pluginCommandConnections.clear();
  // Nothing can report back now, so no token is still owed a reply. The
  // RPC listener fails any request still waiting when the application
  // quits, so callers are not left hanging.
  m_inFlightCommands.clear();
}

void MainWindow::pluginDestroyed(QObject* plugin)
{
  auto match = m_inFlightCommands.find(plugin);
  if (match == m_inFlightCommands.end())
    return;

  const quint64 token = match.value();
  m_inFlightCommands.erase(match);
  emit commandCompleted(token, false, tr("The plugin was unloaded."),
                        QVariantMap());
}

MainWindow::CommandStatus MainWindow::handleCommand(const QString& command,
                                                    const QVariantMap& options,
                                                    quint64 token,
                                                    QString* message,
                                                    QVariantMap* result)
{
  if (message != nullptr)
    message->clear();
  if (result != nullptr)
    result->clear();

  // handle a few basic commands
  if (command == "setProjection") {
    if (options.contains("type")) {
      QString type = options.value("type").toString();
      if (type == "perspective")
        setProjectionPerspective();
      else if (type == "orthographic")
        setProjectionOrthographic();
    }
    if (options.contains("perspective"))
      setProjectionPerspective();
    else if (options.contains("orthographic"))
      setProjectionOrthographic();
    return CommandStatus::Finished;
  } else if (command == "setRenderTypes") {
    QStringList enableTypes, disableTypes;
    if (options.contains("types")) {
      enableTypes = options.value("types").toStringList();
    } else {
      // list of true / false types
      for (auto key : options.keys()) {
        if (options.value(key).toBool())
          enableTypes << key;
        else
          disableTypes << key;
      }
    }
    setActiveDisplayTypes(enableTypes);
    setDisabledDisplayTypes(disableTypes);
    return CommandStatus::Finished;
  } else if (command == "addLayer") {
    if (m_molecule == nullptr) {
      if (message != nullptr)
        *message = tr("No molecule is open.");
      return CommandStatus::Failed;
    }

    // A new layer is appended after every existing one (see
    // QtGui::RWLayerManager::addLayer()), so its id is simply the layer
    // count before it is added.
    const size_t newLayerId = m_layerModel->layerCount();
    addLayer();
    refreshDisplayTypes();

    if (result != nullptr) {
      result->insert("layer", static_cast<int>(newLayerId));
      result->insert("count", static_cast<int>(m_layerModel->layerCount()));
    }
    return CommandStatus::Finished;
  } else if (command == "removeLayer") {
    if (m_molecule == nullptr) {
      if (message != nullptr)
        *message = tr("No molecule is open.");
      return CommandStatus::Failed;
    }

    size_t layer = 0;
    if (!layerIdFromOptions(options, message, &layer))
      return CommandStatus::Failed;

    if (m_layerModel->layerCount() <= 1) {
      if (message != nullptr)
        *message = tr("Cannot remove the last remaining layer.");
      return CommandStatus::Failed;
    }

    removeLayer(layer);
    refreshDisplayTypes();

    if (result != nullptr)
      result->insert("count", static_cast<int>(m_layerModel->layerCount()));
    return CommandStatus::Finished;
  } else if (command == "setActiveLayer") {
    if (m_molecule == nullptr) {
      if (message != nullptr)
        *message = tr("No molecule is open.");
      return CommandStatus::Failed;
    }

    size_t layer = 0;
    if (!layerIdFromOptions(options, message, &layer))
      return CommandStatus::Failed;

    setActiveLayer(layer);
    refreshDisplayTypes();

    if (result != nullptr) {
      result->insert("layer", static_cast<int>(layer));
      result->insert("count", static_cast<int>(m_layerModel->layerCount()));
    }
    return CommandStatus::Finished;
  } else if (command == "setLayerVisible" || command == "getLayerVisible") {
    if (m_molecule == nullptr) {
      if (message != nullptr)
        *message = tr("No molecule is open.");
      return CommandStatus::Failed;
    }

    size_t layer = 0;
    if (!layerIdFromOptions(options, message, &layer))
      return CommandStatus::Failed;

    if (command == "setLayerVisible") {
      if (!options.contains("visible") ||
          options.value("visible").metaType().id() != QMetaType::Bool) {
        if (message != nullptr)
          *message = tr("'visible' must be true or false.");
        return CommandStatus::Failed;
      }
      setLayerVisible(layer, options.value("visible").toBool());
      refreshDisplayTypes();
    }

    if (result != nullptr) {
      result->insert("layer", static_cast<int>(layer));
      result->insert("visible", m_layerModel->layerVisible(layer));
      result->insert("count", static_cast<int>(m_layerModel->layerCount()));
    }
    return CommandStatus::Finished;
  } else if (command == "setLayerLocked" || command == "getLayerLocked") {
    if (m_molecule == nullptr) {
      if (message != nullptr)
        *message = tr("No molecule is open.");
      return CommandStatus::Failed;
    }

    size_t layer = 0;
    if (!layerIdFromOptions(options, message, &layer))
      return CommandStatus::Failed;

    if (command == "setLayerLocked") {
      if (!options.contains("locked") ||
          options.value("locked").metaType().id() != QMetaType::Bool) {
        if (message != nullptr)
          *message = tr("'locked' must be true or false.");
        return CommandStatus::Failed;
      }
      setLayerLocked(layer, options.value("locked").toBool());
      refreshDisplayTypes();
    }

    if (result != nullptr) {
      result->insert("layer", static_cast<int>(layer));
      result->insert("locked", m_layerModel->layerLocked(layer));
      result->insert("count", static_cast<int>(m_layerModel->layerCount()));
    }
    return CommandStatus::Finished;
  }

  // Molecule management. These reuse the code behind the menus and the
  // molecule list, and never prompt: a molecule with unsaved changes is only
  // closed when the caller says to discard them. Messages are plain strings
  // (not tr()): they are for scripts.
  if (command == "newMolecule") {
    newMolecule();
    if (result != nullptr)
      *result = moleculePosition();
    return CommandStatus::Finished;
  } else if (command == "setActiveMolecule" || command == "closeMolecule") {
    const QList<Molecule*> molecules = m_moleculeModel->molecules();
    const bool closing = command == "closeMolecule";

    // closeMolecule defaults to the active molecule; setActiveMolecule has to
    // be told which one.
    int index = molecules.indexOf(m_molecule);
    IndexStatus status =
      index >= 0 ? IndexStatus::Valid : IndexStatus::OutOfRange;
    if (!closing || options.contains("index"))
      status = indexFromOptions(options, QStringLiteral("index"),
                                static_cast<int>(molecules.size()), &index);
    if (status != IndexStatus::Valid) {
      if (message != nullptr)
        *message = moleculeIndexMessage(status, index, molecules.size());
      return CommandStatus::Failed;
    }
    Molecule* target = molecules[index];

    if (closing) {
      // Only a real true discards; "yes" or 1 do not.
      const QVariant discard = options.value("discard");
      const bool discarding =
        discard.metaType().id() == QMetaType::Bool && discard.toBool();
      if (isModified(target) && !discarding) {
        if (message != nullptr)
          *message = tr("The molecule has unsaved changes; pass "
                        "discard: true to close it anyway.");
        return CommandStatus::Failed;
      }
      closeMolecule(target);
    } else {
      // Clicking the active molecule in the list does this too.
      setMolecule(target);
    }

    if (result != nullptr)
      *result = moleculePosition();
    return CommandStatus::Finished;
  } else if (command == "undo" || command == "redo") {
    const bool undoing = command == "undo";
    if (!(undoing ? canUndo() : canRedo())) {
      if (message != nullptr)
        *message = undoing ? tr("There is nothing to undo.")
                           : tr("There is nothing to redo.");
      return CommandStatus::Failed;
    }

    if (undoing)
      undoEdit();
    else
      redoEdit();

    if (result != nullptr)
      *result = undoState();
    return CommandStatus::Finished;
  } else if (command == "activateTool") {
    if (activeGLWidget() == nullptr) {
      if (message != nullptr)
        *message = tr("There is no active view.");
      return CommandStatus::Failed;
    }

    // By object name, the "name" that toolSummaries() reports.
    const QString name = options.value("name").toString();
    const QVariantList tools = toolSummaries();
    const bool found =
      !name.isEmpty() &&
      std::any_of(tools.begin(), tools.end(), [&name](const QVariant& tool) {
        return tool.toMap().value("name") == name;
      });
    if (!found) {
      if (message != nullptr)
        *message = tr("Unknown tool '%1'.").arg(name);
      return CommandStatus::Failed;
    }

    setActiveTool(name);

    if (result != nullptr) {
      QString activeName;
      for (const QVariant& tool : toolSummaries()) {
        if (tool.toMap().value("active").toBool())
          activeName = tool.toMap().value("name").toString();
      }
      result->insert("tool", activeName);
    }
    return CommandStatus::Finished;
  }

  // Every remaining command comes from a plugin. Refuse them here when there
  // is no active molecule (only possible before the first file has loaded),
  // rather than relying on each plugin to notice. This is reported like a
  // plugin's own commandFailed(), so RPC callers get a failure, not "Method
  // not found". An empty molecule is still a molecule: plugins decide those.
  if (m_molecule == nullptr && !commandCreatesMolecule(command) &&
      (m_toolCommandMap.contains(command) ||
       m_extensionCommandMap.contains(command))) {
    if (message != nullptr)
      *message = tr("No molecule");
    return CommandStatus::Failed;
  }

  // pass any remaining commands to the tools or extensions
  if (m_toolCommandMap.contains(command)) {
    // get the active widget
    GLWidget* glWidget =
      qobject_cast<GLWidget*>(m_multiViewWidget->activeWidget());

    if (glWidget == nullptr)
      return CommandStatus::NotHandled;

    QString toolName = m_toolCommandMap.value(command);
    auto* currentTool = glWidget->activeTool();

    // find the requested tool
    auto* tool = currentTool;
    foreach (ToolPlugin* toolPlugin, glWidget->tools()) {
      if (toolPlugin->name() == toolName) {
        glWidget->setActiveTool(toolPlugin);
        tool = toolPlugin;
        break;
      }
    }

    if (tool == nullptr)
      return CommandStatus::NotHandled;
    if (m_inFlightCommands.contains(tool))
      return CommandStatus::Busy;

    connectCommandSignals(tool);
    beginPluginCommand(tool);
    bool claimed = tool->handleCommand(command, options);
    glWidget->setActiveTool(currentTool);
    return endPluginCommand(tool, claimed, token, message, result);
  } else if (m_extensionCommandMap.contains(command)) {
    auto* extension = m_extensionCommandMap.value(command);
    if (extension == nullptr)
      return CommandStatus::NotHandled;
    if (m_inFlightCommands.contains(extension))
      return CommandStatus::Busy;

    connectCommandSignals(extension);
    beginPluginCommand(extension);
    bool claimed = extension->handleCommand(command, options);
    return endPluginCommand(extension, claimed, token, message, result);
  }
  return CommandStatus::NotHandled;
}

} // namespace Avogadro
