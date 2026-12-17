/*
 * Copyright (C) EdgeTX
 *
 * Based on code named
 *   opentx - https://github.com/opentx/opentx
 *   th9x - http://code.google.com/p/th9x
 *   er9x - http://code.google.com/p/er9x
 *   gruvin9x - http://code.google.com/p/gruvin9x
 *
 * License GPLv2: http://www.gnu.org/licenses/gpl-2.0.html
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */

#include <math.h>
#include "logsdialog.h"
#include "appdata.h"
#include "ui_logsdialog.h"
#include "helpers.h"
#if defined _MSC_VER || !defined __GNUC__
#include <windows.h>
#else
#include <unistd.h>
#endif


#include <QThread>
#include <QTimer>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QProgressBar>
#include <QVBoxLayout>
#include <QLabel>
#include <QAbstractTableModel>
#include <QTableView>
#include <QHeaderView>
#include <QItemSelectionModel>
#include <atomic>
#include <limits>

static const int kCsvBatchRows          = 500;   // max rows in one batch
static const int kCsvBatchMs            = 100;   // max time before a partial batch is sent
static const int kCsvMaxPendingBatches  = 3;     // batches sent but not yet consumed by GUI
static const int kPlotMinIntervalMs     = 200;   // min period of plot refresh while loading
static const int kPlotMaxIntervalMs     = 15000; // max period of plot refresh while loading
static const int kMaxPlotPoints         = 1000;  // max points of one graph kept in the plot
static const int kGraphReloadMs         = 60;    // throttle of graph reloading on pan/zoom


//-------------------------- CSV worker (runs in a separate thread) --------------------------//
static bool parseDateTimeFast(const QString &ds, const QString &ts, QDate &d, QTime &t)
{
  if (ds.size() != 10 || ts.size() != 12 ||
      ds.at(4) != '-' || ds.at(7) != '-' ||
      ts.at(2) != ':' || ts.at(5) != ':' || ts.at(8) != '.') {
    return false;
  }
  const QStringView dv(ds);
  const QStringView tv(ts);
  bool ok[7];
  const int year  = dv.mid(0, 4).toInt(&ok[0]);
  const int month = dv.mid(5, 2).toInt(&ok[1]);
  const int day   = dv.mid(8, 2).toInt(&ok[2]);
  const int hour  = tv.mid(0, 2).toInt(&ok[3]);
  const int min   = tv.mid(3, 2).toInt(&ok[4]);
  const int sec   = tv.mid(6, 2).toInt(&ok[5]);
  const int msec  = tv.mid(9, 3).toInt(&ok[6]);
  for (int i = 0; i < 7; i++) {
    if (!ok[i]) return false;
  }
  d = QDate(year, month, day);
  t = QTime(hour, min, sec, msec);
  return true;
}

void CsvWorker::process()
{
  QFile file(m_fileName);

  if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
    emit parsingFinished(false, 0, 0, false);
    return;
  }

  const qint64 totalBytes = file.size();

  if (!QString::fromUtf8(file.readLine()).startsWith("Date,Time")) {
    emit parsingFinished(false, 0, 0, false);
    return;
  }
  file.reset();

  int errors = 0;
  int lines = -1;
  int numfields = -1;

  QStringList header;          // "MSecsSinceEpoch" + file header
  QVector<bool> numeric;       // column types, detected on the first data row
  bool typesKnown = false;
  LogData batch;
  QDate baseDate;
  int baseHour = -1;
  qint64 baseMs = 0;

  auto startBatch = [&]() {
    batch = LogData();
    batch.header = header;
    batch.cols.resize(header.count() - 3);
    for (int k = 0; k < batch.cols.size(); k++) {
      batch.cols[k].name = header.at(k + 3);
      batch.cols[k].numeric = numeric.at(k);
      if (numeric.at(k)) batch.cols[k].num.reserve(kCsvBatchRows);
      else batch.cols[k].str.reserve(kCsvBatchRows);
    }
    batch.msecs.reserve(kCsvBatchRows);
    batch.date.reserve(kCsvBatchRows);
    batch.time.reserve(kCsvBatchRows);
  };

  QElapsedTimer flushTimer;
  flushTimer.start();

  auto flushBatch = [&]() {
    if (batch.isEmpty()) return;
    // wait until the GUI thread has consumed previous batches (or we are cancelled)
    while (m_pending.load(std::memory_order_relaxed) >= kCsvMaxPendingBatches &&
           !m_abort.load(std::memory_order_relaxed)) {
      QThread::msleep(2);
    }
    m_pending.fetch_add(1, std::memory_order_relaxed);
    emit batchReady(batch);
    emit progress(file.pos(), totalBytes);
    startBatch();
    flushTimer.restart();
  };

  while (!file.atEnd() && !m_abort.load(std::memory_order_relaxed)) {
    QString line = QString::fromUtf8(file.readLine()).trimmed();
    QStringList columns = line.split(',');

    if (numfields == -1) {
      numfields = columns.count();
    }

    if (columns.count() == numfields) {
      if (lines == -1) {
        header = QStringList("MSecsSinceEpoch") << columns;
      } else {
        bool rowOk = false;
        QDate d;
        QTime t;
        bool haveDateTime = parseDateTimeFast(columns.at(0), columns.at(1), d, t);

        if (!haveDateTime) {
          QStringList sDate = columns.at(0).split("-");
          QStringList sTime = columns.at(1).split(":");
          QStringList sSecs;

          if (sTime.count() == 3) {
            sSecs = sTime.at(2).split(".");

            if (sSecs.count() == 1)
              sSecs.append("0");
          }

          if (sDate.count() == 3 && sTime.count() == 3 && sSecs.count() == 2) {
            d = QDate(sDate.at(0).toInt(), sDate.at(1).toInt(), sDate.at(2).toInt());
            t = QTime(sTime.at(0).toInt(), sTime.at(1).toInt(), sSecs.at(0).toInt(), sSecs.at(1).toInt());
            haveDateTime = true;
          }
        }

        if (haveDateTime) {
          if (d.isValid() && t.isValid()) {
            rowOk = true;
            const int ncols = columns.count() - 2;

            if (!typesKnown) {
              numeric.resize(ncols);
              for (int k = 0; k < ncols; k++) {
                bool ok = false;
                columns.at(k + 2).toDouble(&ok);
                numeric[k] = ok;
              }
              typesKnown = true;
              startBatch();
            }

            // QDateTime(d, t) (local time) is slow, so it is evaluated once per hour
            if (d != baseDate || t.hour() != baseHour) {
              baseMs = QDateTime(d, QTime(t.hour(), 0)).toMSecsSinceEpoch();
              baseDate = d;
              baseHour = t.hour();
            }
            batch.msecs.append(baseMs + (qint64(t.minute()) * 60 + t.second()) * 1000 + t.msec());
            batch.date.append(d);
            batch.time.append(t);

            for (int k = 0; k < ncols; k++) {
              if (numeric.at(k)) {
                bool ok = false;
                const double v = columns.at(k + 2).toDouble(&ok);
                batch.cols[k].num.append(ok ? v : std::numeric_limits<double>::quiet_NaN());
              } else {
                batch.cols[k].str.append(columns.at(k + 2));
              }
            }
          }
        }
        if (!rowOk) {
          errors++;
        }
      }
    } else {
      errors++;
    }
    lines++;

    if (batch.rowCount() >= kCsvBatchRows || flushTimer.elapsed() >= kCsvBatchMs) {
      flushBatch();
    }
  }

  // send what has been parsed so far (also when cancelled: processed data must be kept)
  flushBatch();
  emit progress(file.pos(), totalBytes);
  emit parsingFinished(true, errors, lines, m_abort.load(std::memory_order_relaxed));
}

LogsDialog::LogsDialog(QWidget *parent) :
  QDialog(parent, Qt::WindowTitleHint | Qt::WindowSystemMenuHint),
  ui(new Ui::LogsDialog),
  tracerMaxAlt(0),
  cursorA(0),
  cursorB(0),
  cursorLine(0)
{
  csvlog.clear();

  ui->setupUi(this);
  setWindowIcon(CompanionIcon("logs.png"));

  // logTable is a QTableView showing csvlog through the model
  logModel = new LogTableModel(&csvlog, this);
  ui->logTable->setModel(logModel);
  ui->logTable->setSelectionBehavior(QAbstractItemView::SelectRows);

  // graphs get new data (from csvlog) when the time axis is moved or zoomed
  graphReloadTimer = new QTimer(this);
  graphReloadTimer->setSingleShot(true);
  connect(graphReloadTimer, &QTimer::timeout, this, &LogsDialog::onGraphReloadTimer);

  plotLock=false;

  colors.append(Qt::green);
  colors.append(Qt::red);
  colors.append(Qt::magenta);
  colors.append(Qt::cyan);
  colors.append(Qt::blue);
  colors.append(Qt::yellow);
  colors.append(Qt::darkGreen);
  colors.append(Qt::darkRed);
  colors.append(Qt::darkMagenta);
  colors.append(Qt::darkCyan);
  colors.append(Qt::darkBlue);
  colors.append(Qt::darkYellow);
  pen.setWidthF(1.0);

  // create and prepare a plot title layout element
  QCPTextElement *title = new QCPTextElement(ui->customPlot);
  QFont titlefont = font();
  titlefont.setBold(true);
  title->setText(tr("Telemetry logs"));
  title->setFont(titlefont);

  // add it to the main plot layout
  ui->customPlot->plotLayout()->insertRow(0);
  ui->customPlot->plotLayout()->addElement(0, 0, title);
  ui->customPlot->setNoAntialiasingOnDrag(true);
  ui->customPlot->setInteractions(QCP::iRangeDrag | QCP::iRangeZoom | QCP::iSelectAxes | QCP::iSelectLegend | QCP::iSelectPlottables);

  axisRect = ui->customPlot->axisRect();

  // configure bottom axis to show time instead of number:
  axisRect->axis(QCPAxis::atBottom)->setLabel(tr("Time (hh:mm:ss.ms)"));
  QSharedPointer<QCPAxisTickerDateTime> timeTicker(new QCPAxisTickerDateTime);
  timeTicker->setDateTimeFormat("hh:mm:ss.zzz");
  axisRect->axis(QCPAxis::atBottom)->setTicker(timeTicker);
  QDateTime now = QDateTime::currentDateTime();
  axisRect->axis(QCPAxis::atBottom)->setRange(QCPAxisTickerDateTime::dateTimeToKey(now.addSecs(-60 * 60 * 2)),
                                              QCPAxisTickerDateTime::dateTimeToKey(now));
  axisRect->axis(QCPAxis::atLeft)->setTickLabels(false);
  axisRect->addAxis(QCPAxis::atLeft);
  axisRect->addAxis(QCPAxis::atRight);
  axisRect->axis(QCPAxis::atLeft, 1)->setVisible(false);
  axisRect->axis(QCPAxis::atRight, 1)->setVisible(false);

  QFont legendFont = font();
  legendFont.setPointSize(10);
  ui->customPlot->legend->setFont(legendFont);
  ui->customPlot->legend->setSelectedFont(legendFont);
  axisRect->insetLayout()->setInsetAlignment(0, Qt::AlignTop | Qt::AlignLeft);

  rightLegend = new QCPLegend;
  axisRect->insetLayout()->addElement(rightLegend, Qt::AlignTop | Qt::AlignRight);
  rightLegend->setLayer("legend");
  rightLegend->setFont(legendFont);
  rightLegend->setSelectedFont(legendFont);
  rightLegend->setVisible(false);

  ui->customPlot->setAutoAddPlottableToLegend(false);

  QString path = g.gePath();      // dekki uncomm before build
  //QString path;                     // dekki delete before build
  if (path.isEmpty() || !QFile(path).exists()) {
    ui->mapsButton->hide();
  }

  ui->SaveSession_PB->setEnabled(false);

  // connect slot that ties some axis selections together (especially opposite axes):
  connect(ui->customPlot, &QCustomPlot::selectionChangedByUser, this, &LogsDialog::selectionChanged);
  // connect slots that takes care that when an axis is selected, only that direction can be dragged and zoomed:
  connect(ui->customPlot, &QCustomPlot::mousePress, this, &LogsDialog::mousePress);
  connect(ui->customPlot, &QCustomPlot::mouseWheel, this, &LogsDialog::mouseWheel);

  // make left axes transfer its range to right axes:
  connect(axisRect->axis(QCPAxis::atLeft), static_cast<void(QCPAxis::*)(const QCPRange&)>(&QCPAxis::rangeChanged), this, &LogsDialog::yAxisChangeRanges);
  connect(axisRect->axis(QCPAxis::atBottom), static_cast<void(QCPAxis::*)(const QCPRange&)>(&QCPAxis::rangeChanged), this, &LogsDialog::xAxisRangeChanged);
  // connect some interaction slots:
  connect(title, &QCPTextElement::doubleClicked, this, &LogsDialog::titleDoubleClicked);
  connect(ui->customPlot, &QCustomPlot::axisDoubleClick, this, &LogsDialog::axisLabelDoubleClick);
  connect(ui->customPlot, &QCustomPlot::legendDoubleClick, this, &LogsDialog::legendDoubleClick);
  connect(ui->FieldsTW, &QTableWidget::itemSelectionChanged, this, &LogsDialog::plotLogs);
  connect(ui->logTable->selectionModel(), &QItemSelectionModel::selectionChanged, this, &LogsDialog::plotLogs);
  connect(ui->Reset_PB, &QPushButton::clicked, this, [this]() {
    ui->ZoomX_ChkB->setChecked(false);
    ui->ZoomY_ChkB->setChecked(false);
    ui->CommonAxes_ChkB->setChecked(false);
    plotLogs();
  });
  connect(ui->CommonAxes_ChkB, &QPushButton::clicked, this, &LogsDialog::plotLogs);
  connect(ui->SaveSession_PB, &QPushButton::clicked, this, &LogsDialog::saveSession);
  connect(ui->fileOpen_PB, &QPushButton::clicked, this, &LogsDialog::fileOpen);
  connect(ui->mapsButton, &QPushButton::clicked, this, &LogsDialog::mapsButtonClicked);
  connect(ui->sessions_CB, static_cast<void(QComboBox::*)(int)>(&QComboBox::currentIndexChanged), this, &LogsDialog::sessionsCurrentIndexChanged);
}

LogsDialog::~LogsDialog()
{
  // stop and join the CSV thread if the dialog is closed while a file is being processed
  if (csvThread) {
    if (csvWorker) csvWorker->cancel();
    csvThread->quit();
    csvThread->wait();
  }
  delete ui;
}

void LogsDialog::titleDoubleClicked(QMouseEvent *evt)
{
  // Set the plot title by double clicking on it
  QCPTextElement *title = qobject_cast<QCPTextElement*>(sender());
  if (title) {
    bool ok;
    QString newTitle = QInputDialog::getText(this, tr("Plot Title Change"), tr("New plot title:"), QLineEdit::Normal, title->text(), &ok);
    if (ok) {
      title->setText(newTitle);
      ui->customPlot->replot();
    }
  }
}

void LogsDialog::axisLabelDoubleClick(QCPAxis *axis, QCPAxis::SelectablePart part)
{
  // Set an axis label by double clicking on it
  if (part == QCPAxis::spAxisLabel) {
    // only react when the actual axis label is clicked, not tick label or axis backbone
    bool ok;
    QString newLabel = QInputDialog::getText(this, tr("Axis Label Change"), tr("New axis label:"), QLineEdit::Normal, axis->label(), &ok);
    if (ok) {
      axis->setLabel(newLabel);
      ui->customPlot->replot();
    }
  }
}

void LogsDialog::legendDoubleClick(QCPLegend *legend, QCPAbstractLegendItem *item)
{
  // Rename a graph by double clicking on its legend item
  if (item) {
    // only react if item was clicked (user could have clicked on border padding of legend where there is no item, then item is 0)
    QCPPlottableLegendItem *plItem = qobject_cast<QCPPlottableLegendItem*>(item);
    bool ok;
    QString newName = QInputDialog::getText(this, tr("Graph Name Change"), tr("New graph name:"), QLineEdit::Normal, plItem->plottable()->name(), &ok);
    if (ok) {
      plItem->plottable()->setName(newName);
      ui->customPlot->replot();
    }
  }
}

void LogsDialog::selectionChanged()
{

  if (plotLock) return;

  // handle bottom axis and tick labels as one selectable object:
  if (axisRect->axis(QCPAxis::atBottom)->selectedParts().testFlag(QCPAxis::spAxis) ||
    axisRect->axis(QCPAxis::atBottom)->selectedParts().testFlag(QCPAxis::spTickLabels))
  {
    axisRect->axis(QCPAxis::atBottom)->setSelectedParts(QCPAxis::spAxis |
      QCPAxis::spTickLabels);
  }
  // make left and right axes be selected synchronously,
  // and handle axis and tick labels as one selectable object:
  if (axisRect->axis(QCPAxis::atLeft)->selectedParts().testFlag(QCPAxis::spAxis) ||
    axisRect->axis(QCPAxis::atLeft)->selectedParts().testFlag(QCPAxis::spTickLabels) ||
    (
      axisRect->axis(QCPAxis::atRight)->visible() &&
      (axisRect->axis(QCPAxis::atRight)->selectedParts().testFlag(QCPAxis::spAxis) ||
      axisRect->axis(QCPAxis::atRight)->selectedParts().testFlag(QCPAxis::spTickLabels))
    ) || (
      axisRect->axis(QCPAxis::atLeft, 1)->visible() &&
      (axisRect->axis(QCPAxis::atLeft, 1)->selectedParts().testFlag(QCPAxis::spAxis) ||
      axisRect->axis(QCPAxis::atLeft, 1)->selectedParts().testFlag(QCPAxis::spTickLabels))
    ) || (
      axisRect->axis(QCPAxis::atRight)->visible() &&
      (axisRect->axis(QCPAxis::atRight, 1)->selectedParts().testFlag(QCPAxis::spAxis) ||
      axisRect->axis(QCPAxis::atRight, 1)->selectedParts().testFlag(QCPAxis::spTickLabels))
    )
  ) {
    axisRect->axis(QCPAxis::atLeft)->setSelectedParts(QCPAxis::spAxis |
      QCPAxis::spTickLabels);
    if (axisRect->axis(QCPAxis::atRight)->visible()) {
      axisRect->axis(QCPAxis::atRight)->setSelectedParts(QCPAxis::spAxis |
        QCPAxis::spTickLabels);
      if (axisRect->axis(QCPAxis::atLeft, 1)->visible()) {
        axisRect->axis(QCPAxis::atLeft, 1)->setSelectedParts(QCPAxis::spAxis |
          QCPAxis::spTickLabels);
        if (axisRect->axis(QCPAxis::atRight, 1)->visible()) {
          axisRect->axis(QCPAxis::atRight, 1)->setSelectedParts(QCPAxis::spAxis |
            QCPAxis::spTickLabels);
        }
      }
    }
  }

  // synchronize selection of graphs with selection of corresponding legend items:
  for (int i=0; i<ui->customPlot->graphCount(); ++i) {
    QCPGraph *graph = ui->customPlot->graph(i);
    QCPPlottableLegendItem *item = ui->customPlot->legend->itemWithPlottable(graph);
    if (item == NULL) item = rightLegend->itemWithPlottable(graph);
    if (item->selected() || graph->selected()) {
      item->setSelected(true);
      graph->setSelection(QCPDataSelection(graph->data()->dataRange()));
    }
  }
}

QList<QStringList> LogsDialog::filterGePoints(const QList<QStringList> & input)
{
  QList<QStringList> result;

  int n = input.count();
  if (n == 0) {
    return result;
  }

  int gpscol = 0;
  for (int i=1; i<input.at(0).count(); i++) {
    if (input.at(0).at(i) == "GPS") {
      gpscol=i;
    }
  }
  if (gpscol == 0) {
    QMessageBox::critical(this, tr("Error: no GPS data found"),
      tr("The column containing GPS coordinates must be named \"GPS\".\n\n\
The columns for altitude \"GAlt\" and for speed \"GSpd\" are optional"));
    return result;
  }

  result.append(input.at(0));
  bool rangeSelected = ui->logTable->selectionModel()->selectedRows().length() > 0;

  GpsGlitchFilter glitchFilter;
  GpsLatLonFilter latLonFilter;

  for (int i = 1; i < n; i++) {
    if (!rangeSelected || ui->logTable->selectionModel()->isRowSelected(i-1)) {

      GpsCoord coord = extractGpsCoordinates(input.at(i).at(gpscol));

      // glitch filter
      if ( glitchFilter.isGlitch(coord) ) {
        // qDebug() << "filterGePoints(): GPS glitch detected at" << i << coord.latitude << coord.longitude;
        continue;
      }

      // lat long pair filter
      if ( !latLonFilter.isValid(coord) ) {
        // qDebug() << "filterGePoints(): Lat-Lon pair wrong, skipping at" << i << coord.latitude << coord.longitude;
        continue;
      }

      // qDebug() << "point " << latitude << longitude;
      result.append(input.at(i));
    }
  }

  // qDebug() << "filterGePoints(): filtered from" << input.count() << "to " << result.count() << "points";
  return result;
}

void LogsDialog::exportToGoogleEarth()
{
  // filter data points
  QList<QStringList> dataPoints = filterGePoints(csvlog.toStringRows());
  int n = dataPoints.count(); // number of points to export
  if (n == 0) return;

  int gpscol = 0, altcol = 0, speedcol = 0, datecol = 0, timecol = 0;
  double altMultiplier = 1.0;

  QSet<int> extradataCols;

  for (int i = 1; i < dataPoints.at(0).count(); i++) {
    // Date and Time
    // Long,Lat,Course,GPS Speed,GPS Alt
    bool incExtraData = true;

    if (dataPoints.at(0).at(i) == "Date") {
      datecol=i;
      incExtraData = false;
    } else if (dataPoints.at(0).at(i) == "Time") {
      timecol=i;
      incExtraData = false;
    } else if (dataPoints.at(0).at(i) == "GPS") {
      gpscol=i;
      incExtraData = false;
    } else if (dataPoints.at(0).at(i).contains("GAlt")) {
      altcol = i;
      incExtraData = false;
      if (dataPoints.at(0).at(i).contains("(ft)")) {
        altMultiplier = 0.3048;    // feet to meters
      }
    } else if (dataPoints.at(0).at(i).contains("GSpd")) {
      speedcol = i;
      incExtraData = false;
    }

    if (incExtraData) {
      for (int j = 0; j < ui->FieldsTW->rowCount(); j++) {
        if (ui->FieldsTW->item(j, 0) && ui->FieldsTW->item(j, 0)->isSelected() &&
            ui->FieldsTW->item(j, 0)->data(Qt::DisplayRole).toString() == dataPoints.at(0).at(i)) {
          extradataCols << i; // save data index not selection list index
        }
      }
    }
  }

  if (gpscol == 0 ) {
    return;
  }

  // qDebug() << "gpscol" << gpscol << "altcol" << altcol << "speedcol" << speedcol << "altMultiplier" << altMultiplier;
  const QString geFilename = generateProcessUniqueTempFileName("flight.kml");
  QFile geFile(geFilename);
  if (!geFile.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text)) {
    QMessageBox::warning(this, CPN_STR_TTL_ERROR,
        tr("Cannot write file %1:\n%2.")
        .arg(geFilename)
        .arg(geFile.errorString()));
    return;
  }

  const QString geIconFilename = QStringLiteral("track0.png");
  const QString geIconPath = QFileInfo(geFile).absolutePath() + "/" + geIconFilename;
  if (!QFile::exists(geIconPath)) {
    QFile::copy(":/images/" + geIconFilename, geIconPath);
  }

  QTextStream outputStream(&geFile);

  // file header
  outputStream << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<kml xmlns=\"http://www.opengis.net/kml/2.2\" xmlns:gx=\"http://www.google.com/kml/ext/2.2\">\n";
  outputStream << "\t<Document>\n\t\t<name>" << logFilename << "</name>\n";
  outputStream << "\t\t<Style id=\"multiTrack_n\">\n\t\t\t<IconStyle>\n\t\t\t\t<Icon>\n\t\t\t\t\t<href>" << geIconFilename << "</href>\n\t\t\t\t</Icon>\n\t\t\t</IconStyle>\n\t\t\t<LineStyle>\n\t\t\t\t<color>991081f4</color>\n\t\t\t\t<width>6</width>\n\t\t\t</LineStyle>\n\t\t</Style>\n";
  outputStream << "\t\t<Style id=\"multiTrack_h\">\n\t\t\t<IconStyle>\n\t\t\t\t<scale>0</scale>\n\t\t\t\t<Icon>\n\t\t\t\t\t<href>" << geIconFilename << "</href>\n\t\t\t\t</Icon>\n\t\t\t</IconStyle>\n\t\t\t<LineStyle>\n\t\t\t\t<color>991081f4</color>\n\t\t\t\t<width>8</width>\n\t\t\t</LineStyle>\n\t\t</Style>\n";
  outputStream << "\t\t<StyleMap id=\"multiTrack\">\n\t\t\t<Pair>\n\t\t\t\t<key>normal</key>\n\t\t\t\t<styleUrl>#multiTrack_n</styleUrl>\n\t\t\t</Pair>\n\t\t\t<Pair>\n\t\t\t\t<key>highlight</key>\n\t\t\t\t<styleUrl>#multiTrack_h</styleUrl>\n\t\t\t</Pair>\n\t\t</StyleMap>\n";
  outputStream << "\t\t<Style id=\"lineStyle\">\n\t\t\t<LineStyle>\n\t\t\t\t<color>991081f4</color>\n\t\t\t\t<width>6</width>\n\t\t\t</LineStyle>\n\t\t</Style>\n";
  outputStream << "\t\t<Schema id=\"schema\">\n";
  outputStream << "\t\t\t<gx:SimpleArrayField name=\"GPSSpeed\" type=\"float\">\n\t\t\t\t<displayName>GPS Speed</displayName>\n\t\t\t</gx:SimpleArrayField>\n";

  // declare additional fields
  for (auto i = extradataCols.cbegin(), end = extradataCols.cend(); i != end; ++i) {
    QString origName = dataPoints.at(0).at(*i);
    QString safeName = origName;
    safeName.replace(" ","_");
    outputStream << "\t\t\t<gx:SimpleArrayField name=\""<< safeName <<"\" ";
    outputStream << "type=\"string\"";   // additional fields have fixed type: string
    outputStream << ">\n\t\t\t\t<displayName>" << origName << "</displayName>\n\t\t\t</gx:SimpleArrayField>\n";
  }

  QString planeName;
  if (logFilename.indexOf("-") > 0) {
    planeName = logFilename.left(logFilename.indexOf("-"));
  } else {
    planeName = logFilename;
  }

  outputStream << "\t\t</Schema>\n";
  outputStream << "\t\t<Folder>\n\t\t\t<name>Log Data</name>\n\t\t\t<Placemark>\n\t\t\t\t<name>" << planeName << "</name>";
  outputStream << "\n\t\t\t\t<styleUrl>#multiTrack</styleUrl>";
  outputStream << "\n\t\t\t\t<gx:Track>\n";
  outputStream << "\n\t\t\t\t\t<altitudeMode>absolute</altitudeMode>\n";

  // date and time data points
  for (int i = 1; i < n; i++) {
    QString tstamp = dataPoints.at(i).at(datecol) + QString("T") + dataPoints.at(i).at(timecol) + QString("Z");
    outputStream << "\t\t\t\t\t<when>"<< tstamp <<"</when>\n";
  }

  // coordinate data points
  outputStream.setRealNumberNotation(QTextStream::FixedNotation);
  outputStream.setRealNumberPrecision(8);

  for (int i = 1; i < n; i++) {
    GpsCoord coord = extractGpsCoordinates(dataPoints.at(i).at(gpscol));
    int altitude = altcol ? (dataPoints.at(i).at(altcol).toFloat() * altMultiplier) : 0;
    outputStream << "\t\t\t\t\t<gx:coord>" << coord.longitude << " " << coord.latitude << " " << altitude << " </gx:coord>\n" ;
  }

  // additional data for data points
  outputStream << "\t\t\t\t\t<ExtendedData>\n\t\t\t\t\t\t<SchemaData schemaUrl=\"#schema\">\n";

  if (speedcol) {
    // gps speed data points
    outputStream << "\t\t\t\t\t\t\t<gx:SimpleArrayData name=\"GPSSpeed\">\n";

    for (int i = 1; i < n; i++) {
      outputStream << "\t\t\t\t\t\t\t\t<gx:value>"<< dataPoints.at(i).at(speedcol) <<"</gx:value>\n";
    }
    outputStream << "\t\t\t\t\t\t\t</gx:SimpleArrayData>\n";
  }

  // add values for additional fields
  for (auto i = extradataCols.cbegin(), end = extradataCols.cend(); i != end; ++i) {
    QString safeName = dataPoints.at(0).at(*i);
    safeName.replace(" ","_");
    outputStream << "\t\t\t\t\t\t\t<gx:SimpleArrayData name=\""<< safeName <<"\">\n";

    for (int j = 1; j < n; j++) {
      outputStream << "\t\t\t\t\t\t\t\t<gx:value>"<< dataPoints.at(j).at(*i) <<"</gx:value>\n";
    }

    outputStream << "\t\t\t\t\t\t\t</gx:SimpleArrayData>\n";
  }

  outputStream << "\t\t\t\t\t\t</SchemaData>\n\t\t\t\t\t</ExtendedData>\n\t\t\t\t</gx:Track>\n\t\t\t</Placemark>\n\t\t</Folder>\n\t</Document>\n</kml>";
  geFile.close();

//  QString gepath = g.gePath();      // dekki uncomm before build
  QString gepath;                     // dekki delete before build
  QStringList parameters;
#ifdef __APPLE__
  parameters << "-a";
  parameters << "";
  gePath = "/usr/bin/open";
#endif
  parameters << geFilename;
  QProcess::startDetached("", parameters);
}

void LogsDialog::mapsButtonClicked()
{
  ui->FieldsTW->setDisabled(true);
  ui->logTable->setDisabled(true);

  exportToGoogleEarth();

  ui->FieldsTW->setDisabled(false);
  ui->logTable->setDisabled(false);
}

void LogsDialog::mousePress(QMouseEvent * event)
{
  // if an axis is selected, only allow the direction of that axis to be dragged
  // if no axis is selected, both directions may be dragged

  if (axisRect->axis(QCPAxis::atBottom)->selectedParts().testFlag(QCPAxis::spAxis))
    axisRect->setRangeDrag(axisRect->axis(QCPAxis::atBottom)->orientation());
  else if (axisRect->axis(QCPAxis::atLeft)->selectedParts().testFlag(QCPAxis::spAxis))
    axisRect->setRangeDrag(axisRect->axis(QCPAxis::atLeft)->orientation());
  else
    axisRect->setRangeDrag(Qt::Horizontal | Qt::Vertical);

  if (event->button() == Qt::RightButton) {
    double x = axisRect->axis(QCPAxis::atBottom)->pixelToCoord(event->pos().x());
    placeCursor(x, event->modifiers() & Qt::ShiftModifier);
  }
}

void LogsDialog::placeCursor(double x, bool second)
{
  QCPItemTracer * cursor = second ? cursorB : cursorA;

  if (cursor) {
    cursor->setGraphKey(x);
    cursor->updatePosition();
    cursor->setVisible(true);
  }

  if (cursorA && cursorB) {
    updateCursorsLabel();
  }
}

void LogsDialog::updateCursorsLabel()
{
  QString text = QString("Max Altitude: %1 m\n").arg(tracerMaxAlt->position->value(), 0, 'f', 1);
  if (cursorA->visible() ) {
    text += tr("Cursor A: %1 m").arg(cursorA->position->value(), 0, 'f', 1) + "\n";
  }
  if (cursorB->visible() ) {
    text += tr("Cursor B: %1 m").arg(cursorB->position->value(), 0, 'f', 1) + "\n";
  }
  if (cursorA->visible() && cursorB->visible()) {
    cursorLine->setVisible(true);
    // calc deltas
    double deltaX = cursorB->position->key() - cursorA->position->key();
    double deltaY = cursorB->position->value() - cursorA->position->value();
    double slope = 0;
    if (deltaX != 0) {
      slope = deltaY / deltaX;
    }
    qDebug() << "Cursors: dt:" << formatTimeDelta(deltaX) << "dy:" << deltaY << "rate:" << slope;
    text += tr("Time delta: %1").arg(formatTimeDelta(deltaX)) + "\n";
    text += tr("Climb rate: %1 m/s").arg(slope, 0, 'f', fabs(slope)<1.0 ? 2 : 1) + "\n";
  }
  ui->labelCursors->setText(text);
}

QString LogsDialog::formatTimeDelta(double timeDelta)
{
  if (abs(int(timeDelta)) < 10) {
    return QString("%1 s").arg(timeDelta, 1, 'f', 1);
  }

  int seconds = (int)round(fabs(timeDelta));
  int hours = seconds / 3600;
  seconds %= 3600;
  int minutes = seconds / 60;
  seconds %= 60;

  if (hours) {
    return QString("%1h:%2:%3").arg(hours).arg(minutes, 2, 10, QChar('0')).arg(seconds, 2, 10, QChar('0'));
  }
  else if (minutes) {
    return QString("%1m:%2").arg(minutes).arg(seconds, 2, 10, QChar('0'));
  }
  else {
    return QString("%1 s").arg(seconds);
  }
}

void LogsDialog::mouseWheel()
{
  // if an axis is selected, only allow the direction of that axis to be zoomed
  // if no axis is selected, both directions may be zoomed
  int orientation=0;
  if (ui->ZoomX_ChkB->isChecked()) {
    orientation|=Qt::Horizontal;
  }
  if (ui->ZoomY_ChkB->isChecked()) {
    orientation|=Qt::Vertical;
  }
  if (orientation) {
    axisRect->setRangeZoom((Qt::Orientation)orientation);
  } else {
    axisRect->setRangeZoom(Qt::Horizontal|Qt::Vertical);
  }
}

void LogsDialog::removeAllGraphs()
{
  ui->customPlot->clearGraphs();
  ui->customPlot->clearItems();
  ui->customPlot->legend->setVisible(false);
  rightLegend->clearItems();
  rightLegend->setVisible(false);
  axisRect->axis(QCPAxis::atRight)->setSelectedParts(QCPAxis::spNone);
  axisRect->axis(QCPAxis::atRight)->setVisible(false);
  axisRect->axis(QCPAxis::atLeft)->setSelectedParts(QCPAxis::spNone);
  axisRect->axis(QCPAxis::atLeft)->setTickLabels(false);
  axisRect->axis(QCPAxis::atLeft, 1)->setVisible(false);
  axisRect->axis(QCPAxis::atLeft, 1)->setSelectedParts(QCPAxis::spNone);
  axisRect->axis(QCPAxis::atRight, 1)->setVisible(false);
  axisRect->axis(QCPAxis::atRight, 1)->setSelectedParts(QCPAxis::spNone);
  axisRect->axis(QCPAxis::atBottom)->setSelectedParts(QCPAxis::spNone);
  ui->customPlot->replot();
  tracerMaxAlt = 0;
  cursorA = 0;
  cursorB = 0;
  cursorLine = 0;
  ui->labelCursors->setText("");
  plotSeries.clear();
  if (graphReloadTimer) graphReloadTimer->stop();
}

void LogsDialog::fileOpen()
{
  if (csvThread) return;   // a file is being processed right now

  QString fileName = QFileDialog::getOpenFileName(this, tr("Select your log file"), "lastLogDir");
  if (!fileName.isEmpty()) {
    ui->FileName_LE->setText(fileName);

    // file is parsed in a separate thread, tables and plots are filled in real time
    // (see startCsvParse() and onCsvBatch())
    startCsvParse(fileName);
  }
}

void LogsDialog::saveSession()
{
  int index = ui->sessions_CB->currentIndex();
  // ignore index 0 is its all sessions combined
  if(index > 0) {
    int n = csvlog.rowCount() + 1;     // header + records
    QList<QStringList> sessionCsvLog;
    // add CSV headers from first row of source file
    sessionCsvLog.push_back(csvlog.header);
    // find session breaks
    int currentSession = 0;
    QDateTime lastvalue;
    for (int i = 1; i < n; i++) {
      QDateTime tmp = getRecordTimeStamp(i);
      if (!lastvalue.isValid() || lastvalue.secsTo(tmp) > 60) {
        currentSession++;
      }
      lastvalue = tmp;
      if(currentSession == index) {
        // add records to filtered list
        sessionCsvLog.push_back(csvlog.rowStrings(i - 1));
      }
      else if (currentSession > index) {
        break;
      }
    }
    // save the filtered records to a new file
    QString newFilename = logFilename;
    newFilename.append(QString("-Session%1.csv").arg(index));
    QString filename = QFileDialog::getSaveFileName(this, "Save log", newFilename, "CSV files (.csv);"); // getting the filename (full path)
    QFile data(filename);
    if(data.open(QFile::WriteOnly |QFile::Truncate)) {
      QTextStream output(&data);
      int numRecords = sessionCsvLog.count();
      for(int i = 0; i < numRecords; i++){
        output << sessionCsvLog[i].join(",") << '\n';
      }
    }
    sessionCsvLog.clear();
  }
}

//------------------- CSV loading in a separate thread (replaces cvsFileParse) -------------------//

void LogsDialog::startCsvParse(const QString &fileName)
{
  if (csvThread) return;   // previous file is still being processed

  csvFirstBatch = true;
  plotDirty = false;
  plotInterval = kPlotMinIntervalMs;

  // data which is being loaded must not be exported/saved until loading is finished
  ui->fileOpen_PB->setEnabled(false);
  ui->mapsButton->setEnabled(false);

  if (!plotTimer) {
    plotTimer = new QTimer(this);
    plotTimer->setSingleShot(true);
    connect(plotTimer, &QTimer::timeout, this, &LogsDialog::onPlotTimer);
  }

  // ---- simple progress window: closing it stops the processing ----
  progressDlg = new QDialog(this, Qt::Dialog | Qt::WindowTitleHint | Qt::WindowCloseButtonHint);
  progressDlg->setWindowTitle(tr("Processing log file"));
  progressDlg->setWindowModality(Qt::NonModal);
  progressDlg->setMinimumWidth(380);
  QVBoxLayout *layout = new QVBoxLayout(progressDlg);
  progressLabel = new QLabel(tr("Reading file: %1").arg(QFileInfo(fileName).fileName()), progressDlg);
  progressBar = new QProgressBar(progressDlg);
  progressBar->setRange(0, 1000);
  progressBar->setValue(0);
  progressRowsLabel = new QLabel(tr("Rows loaded: %1").arg(0), progressDlg);
  QLabel *hintLabel = new QLabel(tr("Close this window to stop processing.\n"
                                    "Data processed so far will stay in the table and plots."), progressDlg);
  layout->addWidget(progressLabel);
  layout->addWidget(progressBar);
  layout->addWidget(progressRowsLabel);
  layout->addWidget(hintLabel);
  // QDialog::rejected is emitted when the window is closed (X button, Esc)
  connect(progressDlg, &QDialog::rejected, this, &LogsDialog::cancelCsvParse);
  progressDlg->show();

  // ---- worker thread ----
  qRegisterMetaType<LogData>("LogData");

  csvThread = new QThread(this);
  csvWorker = new CsvWorker(fileName);
  csvWorker->moveToThread(csvThread);

  connect(csvThread, &QThread::started, csvWorker, &CsvWorker::process);
  connect(csvThread, &QThread::finished, csvWorker, &QObject::deleteLater);
  connect(csvWorker, &CsvWorker::batchReady, this, &LogsDialog::onCsvBatch, Qt::QueuedConnection);
  connect(csvWorker, &CsvWorker::progress, this, &LogsDialog::onCsvProgress, Qt::QueuedConnection);
  connect(csvWorker, &CsvWorker::parsingFinished, this, &LogsDialog::onCsvFinished, Qt::QueuedConnection);

  csvThread->start();
}

void LogsDialog::cancelCsvParse()
{
  // already parsed rows are still delivered by the worker and stay in the table and plots
  if (csvWorker) {
    csvWorker->cancel();
  }
}

void LogsDialog::prepareTablesForCsv(const LogData &first)
{
  // This is the former "if (cvsFileParse()) { ... }" block of fileOpen(),
  // executed when the first batch arrives (so the previous file stays untouched
  // if the new file has no data).
  logFilename = QFileInfo(ui->FileName_LE->text()).baseName();

  plotLock = true;

  ui->sessions_CB->clear();
  ui->SaveSession_PB->setEnabled(false);

  // logTable shows csvlog through the model, so csvlog is replaced between begin/end reset
  logModel->beginReset();
  csvlog.clear();
  csvlog.append(first);
  logModel->endReset();

  ui->FieldsTW->clear();
  ui->FieldsTW->setShowGrid(false);
  ui->FieldsTW->setContentsMargins(0, 0, 0, 0);
  ui->FieldsTW->setRowCount(csvlog.header.count() - 3);
  ui->FieldsTW->setColumnCount(1);
  ui->FieldsTW->setHorizontalHeaderLabels(QStringList(tr("Available fields")));

  for (int i = 3; i < csvlog.header.count(); i++) {
    QTableWidgetItem* item= new QTableWidgetItem(csvlog.header.at(i));
    ui->FieldsTW->setItem(i - 3, 0, item);
  }

  ui->FieldsTW->resizeRowsToContents();

  plotLock = false;

  removeAllGraphs();
}

void LogsDialog::adjustLogTableColumns()
{
  const int columns = logModel->columnCount();

  ui->logTable->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
  QVarLengthArray<int> sizes;

  for (int i = 0; i < columns; i++) {
    sizes.append(ui->logTable->columnWidth(i));
  }

  ui->logTable->horizontalHeader()->setSectionResizeMode(QHeaderView::Interactive);

  for (int i = 0; i < columns; i++) {
    if (i == 0)
      ui->logTable->setColumnHidden(i, true); // hide MSecsSinceEpoch column
    else
      ui->logTable->setColumnWidth(i, sizes.at(i));
  }
}

void LogsDialog::onCsvBatch(const LogData &batch)
{
  if (batch.isEmpty()) {
    if (csvWorker) csvWorker->batchConsumed();
    return;
  }

  const bool firstBatch = csvFirstBatch;
  if (firstBatch) {
    csvFirstBatch = false;
    prepareTablesForCsv(batch);       // csvlog = batch
  } else {
    csvlog.append(batch);
  }

  logModel->syncRows();               // logTable shows the new rows

  if (firstBatch) {
    adjustLogTableColumns();
  }

  // let the worker go on
  if (csvWorker) csvWorker->batchConsumed();

  // refresh graphs, but not on every batch: see onPlotTimer()
  plotDirty = true;
  if (!plotTimer->isActive()) {
    plotTimer->start(plotInterval);
  }
}

void LogsDialog::onPlotTimer()
{
  if (!plotDirty) return;
  plotDirty = false;

  if (csvFirstBatch || ui->FieldsTW->selectedItems().isEmpty() || csvlog.rowCount() == 0) {
    return;
  }

  // the refresh period adapts to the duration of plotLogs()
  // (the GUI spends at most ~20-25% of the time on plotting while data is loading)
  QElapsedTimer t;
  t.start();
  plotLogs();
  plotInterval = qBound(kPlotMinIntervalMs, int(t.elapsed()) * 4, kPlotMaxIntervalMs);
}

void LogsDialog::onCsvProgress(qint64 bytesDone, qint64 bytesTotal)
{
  if (!progressDlg) return;

  int value = 0;
  if (bytesTotal > 0) {
    value = int(qMin<qint64>(1000, bytesDone * 1000 / bytesTotal));
  }
  progressBar->setValue(value);
  progressRowsLabel->setText(tr("Rows loaded: %1").arg(csvFirstBatch ? 0 : csvlog.rowCount()));
}

void LogsDialog::onCsvFinished(bool ok, int errors, int lines, bool canceled)
{
  Q_UNUSED(ok);

  if (plotTimer) plotTimer->stop();

  // the worker has already left process(), so the thread ends immediately
  if (csvThread) {
    csvThread->quit();
    csvThread->wait();
    csvThread->deleteLater();   // worker is deleted by QThread::finished -> deleteLater
    csvThread = nullptr;
    csvWorker = nullptr;
  }

  if (progressDlg) {
    QObject::disconnect(progressDlg, &QDialog::rejected, this, &LogsDialog::cancelCsvParse);
    progressDlg->accept();
    progressDlg->deleteLater();
    progressDlg = nullptr;
    progressBar = nullptr;
    progressLabel = nullptr;
    progressRowsLabel = nullptr;
  }

  ui->fileOpen_PB->setEnabled(true);
  ui->mapsButton->setEnabled(true);

  // nothing has been loaded (file can not be opened, wrong header or no data rows):
  // the previously loaded log stays as it was
  if (csvFirstBatch) {
    return;
  }

  if (errors > 1 && !canceled) {
    QMessageBox::warning(this, CPN_STR_APP_NAME, tr("The selected logfile contains %1 invalid lines out of  %2 total lines").arg(errors).arg(lines));
  }

  plotLock = true;
  setFlightSessions();
  plotLock = false;

  adjustLogTableColumns();

  // final refresh with all (or all processed, if cancelled) data
  if (!ui->FieldsTW->selectedItems().isEmpty()) {
    plotLogs();
  }
}

struct FlightSession {
  QDateTime start;
  QDateTime end;
};

QDateTime LogsDialog::getRecordTimeStamp(int index)
{
  //qDebug() << csvlog.at(index).at(0).toLongLong() << QDateTime::fromMSecsSinceEpoch(csvlog.at(index).at(0).toLongLong());
  return QDateTime::fromMSecsSinceEpoch(csvlog.msecs.at(index - 1));   // index 0 was the header
}

QString LogsDialog::generateDuration(const QDateTime & start, const QDateTime & end)
{
  int secs = start.secsTo(end);
  QString durationString;
  if (secs >= 3600) {
    durationString = QString("%1:").arg(secs/3600);
    secs %= 3600;
  }
  durationString += QString("%1:%2").arg(secs/60, 2, 10, QChar('0')).arg(secs%60, 2, 10, QChar('0'));
  return durationString;
}

void LogsDialog::setFlightSessions()
{
  //Stopwatch s("Sessions");

  ui->sessions_CB->clear();
  ui->SaveSession_PB->setEnabled(false);

  int n = csvlog.rowCount() + 1;     // header + records
  // qDebug() << "records" << n;

  // find session breaks
  QList<int> sessions;
  qint64 lastvalue = 0;
  for (int i = 1; i < n; i++) {
    qint64 tmp = csvlog.msecs.at(i - 1);
    if (i == 1 || (tmp - lastvalue) / 1000 > 60) {
      sessions.push_back(i-1);
      // qDebug() << "session index" << i-1;
    }
    lastvalue = tmp;
  }
  sessions.push_back(n-1);

  //now construct a list of sessions with their times
  //total time
  int noSesions = sessions.size() - 1;
  QString label = QString("%1 ").arg(noSesions);
  label += tr(noSesions > 1 ? "sessions" : "session");
  label += " <" + tr("time span ") + generateDuration(getRecordTimeStamp(1), getRecordTimeStamp(n - 1)) + ">";
  ui->sessions_CB->addItem(label);

  // add individual sessions
  if (sessions.size() > 2) {
    for (int i = 1; i < sessions.size(); i++) {
      QDateTime sessionStart = getRecordTimeStamp(sessions.at(i - 1) + 1);
      QDateTime sessionEnd = getRecordTimeStamp(sessions.at(i));
      QString label = sessionStart.toString("HH:mm:ss") + " <" + tr("duration ") + generateDuration(sessionStart, sessionEnd) + ">";
      ui->sessions_CB->addItem(label, sessions.at(i - 1));
      // qDebug() << "added label" << label << sessions.at(i-1);
    }
  }
}

void LogsDialog::sessionsCurrentIndexChanged(int index)
{
  if (plotLock) return;
  plotLock = true;

  ui->logTable->clearSelection();

  if (index != 0) {
    int bottom;
    if (index < ui->sessions_CB->count() - 1) {
      bottom = ui->sessions_CB->itemData(index + 1, Qt::UserRole).toInt();
    } else {
      bottom = logModel->rowCount();
    }

    QModelIndex topLeft = ui->logTable->model()->index(
      ui->sessions_CB->itemData(index, Qt::UserRole).toInt(), 0 , QModelIndex());
    QModelIndex bottomRight = ui->logTable->model()->index(
      bottom - 1, logModel->columnCount() - 1, QModelIndex());

    QItemSelection selection(topLeft, bottomRight);
    ui->logTable->selectionModel()->select(selection, QItemSelectionModel::Select);

    ui->SaveSession_PB->setEnabled(true);
  }
  else {
    ui->SaveSession_PB->setEnabled(false);
  }

  plotLock = false;
  plotLogs();
}

// Row ranges which are selected in logTable (sorted and merged); empty if nothing is selected
RowRanges LogsDialog::selectedRowRanges() const
{
  RowRanges result;
  const int rows = csvlog.rowCount();

  const QItemSelection selection = ui->logTable->selectionModel()->selection();
  for (const QItemSelectionRange &range : selection) {
    if (!range.isValid()) continue;
    const int top = qMax(0, range.top());
    const int bottom = qMin(rows - 1, range.bottom());
    if (top <= bottom) result.append(RowRange(top, bottom));
  }

  std::sort(result.begin(), result.end());

  RowRanges merged;
  for (const RowRange &r : result) {
    if (!merged.isEmpty() && r.first <= merged.last().second + 1) {
      if (r.second > merged.last().second) merged.last().second = r.second;
    } else {
      merged.append(r);
    }
  }
  return merged;
}

std::pair<double, double> LogsDialog::GetMinMaxY() const
{
  double minVal = 0.0;
  double maxVal = 0.0;
  bool found = false;

  if (csvlog.rowCount() == 0) return {0.0, 0.0};

  // selected rows of the log table (all rows if nothing is selected)
  RowRanges ranges = selectedRowRanges();
  if (ranges.isEmpty()) ranges.append(RowRange(0, csvlog.rowCount() - 1));

  // iterate over selected fields to compute global min/max Y
  for (QTableWidgetItem *fieldItem : ui->FieldsTW->selectedItems()) {
    const int col = fieldItem->row() + 3;  // Epoch, Date and Time are first three columns
    if (col >= csvlog.header.count()) continue;

    double mn, mx;
    if (!csvlog.minMax(col, ranges, mn, mx)) continue;

    if (!found) {
      minVal = mn;
      maxVal = mx;
      found = true;
    } else {
      if (mn < minVal) minVal = mn;
      if (mx > maxVal) maxVal = mx;
    }
  }

  if (!found) return {0.0, 0.0};
  return {minVal, maxVal};
}

// Loads the data of the graphs from csvlog: only the rows which are visible on the time axis
// (plus a 10% margin), at most kMaxPlotPoints points per graph. Called after plotLogs() and
// every time the time axis is moved or zoomed, the previous points are dropped.
void LogsDialog::reloadGraphData()
{
  const int nSeries = plotSeries.size();
  if (nSeries == 0 || ui->customPlot->graphCount() != nSeries || csvlog.rowCount() == 0) return;

  if (!plotHasSelection) {
    plotRanges.clear();
    plotRanges.append(RowRange(0, csvlog.rowCount() - 1));
  }

  // rows visible on the time axis
  const QCPRange xr = axisRect->axis(QCPAxis::atBottom)->range();
  const double margin = xr.size() * 0.1;
  const qint64 fromMs = QCPAxisTickerDateTime::keyToDateTime(xr.lower - margin).toMSecsSinceEpoch();
  const qint64 toMs = QCPAxisTickerDateTime::keyToDateTime(xr.upper + margin).toMSecsSinceEpoch();
  const int first = qMax(0, csvlog.lowerBoundMs(fromMs) - 1);
  const int last = qMin(csvlog.rowCount() - 1, csvlog.upperBoundMs(toMs));

  // intersection of the visible rows and the selected rows
  RowRanges segs;
  qint64 total = 0;
  for (const RowRange &r : plotRanges) {
    const int a = qMax(r.first, first);
    const int b = qMin(r.second, last);
    if (a <= b) {
      segs.append(RowRange(a, b));
      total += b - a + 1;
    }
  }

  QVector<int> rows;

  for (int i = 0; i < nSeries; i++) {
    const PlotSeries &s = plotSeries.at(i);
    QCPGraph *graph = ui->customPlot->graph(i);

    csvlog.decimate(s.column, segs, total, kMaxPlotPoints, rows);

    QVector<double> xs, ys;
    xs.reserve(rows.size());
    ys.reserve(rows.size());
    for (int r : rows) {
      double y = csvlog.value(s.column, r);
      if (s.normalized) y = s.factor * (y - s.minY);
      xs.append(QCPAxisTickerDateTime::dateTimeToKey(QDateTime::fromMSecsSinceEpoch(csvlog.msecs.at(r))));
      ys.append(y);
    }

    graph->setData(xs, ys);

    if (xs.isEmpty()) continue;

    if (!tracerMaxAlt && (s.name.endsWith("(m)") ||
        s.name.endsWith(" Alt") ||
        s.name.endsWith("(ft)"))) {
      coords_t c;
      c.name = s.name;
      c.x = xs;
      c.y = ys;
      addMaxAltitudeMarker(c, graph);
      countNumberOfThrows(c, graph);
      addCursor(&cursorA, graph, Qt::blue);
      addCursor(&cursorB, graph, Qt::red);
      addCursorLine(&cursorLine, graph, Qt::black);
    }
    else if (tracerMaxAlt && tracerMaxAlt->graph() == graph) {
      // maximum of the visible part of the graph
      int positionIndex = 0;
      for (int k = 1; k < ys.size(); k++) {
        if (ys.at(k) > ys.at(positionIndex)) positionIndex = k;
      }
      tracerMaxAlt->setGraphKey(xs.at(positionIndex));
      tracerMaxAlt->updatePosition();
    }
  }

  if (cursorA && cursorB && tracerMaxAlt) {
    cursorA->updatePosition();
    cursorB->updatePosition();
    updateCursorsLabel();
  }
}

void LogsDialog::onGraphReloadTimer()
{
    reloadGraphData();
    ui->customPlot->replot();
}

void LogsDialog::xAxisRangeChanged(const QCPRange &)
{
  // time axis was moved or zoomed: graphs get the data of the new visible range
  if (plotLock || xRangeSync || plotSeries.isEmpty()) return;

  if (!graphReloadTimer->isActive()) {
    graphReloadTimer->start(kGraphReloadMs);
  }
}

void LogsDialog::plotLogs()
{
  if (plotLock) return;

  if (!ui->FieldsTW->selectedItems().length()) {
    removeAllGraphs();
    return;
  }

  const int totalRows = csvlog.rowCount();
  if (totalRows == 0) {
    removeAllGraphs();
    return;
  }

  plotsCollection plots;

  bool useCommonAxes = ui->CommonAxes_ChkB->isChecked();

  // selected rows (all rows if nothing is selected)
  RowRanges ranges = selectedRowRanges();
  const bool hasLogSelection = !ranges.isEmpty();
  if (!hasLogSelection) {
    ranges.append(RowRange(0, totalRows - 1));
  }

  // time span of the plotted rows (records are chronological)
  {
    const double t0 = QCPAxisTickerDateTime::dateTimeToKey(QDateTime::fromMSecsSinceEpoch(csvlog.msecs.at(ranges.first().first)));
    const double t1 = QCPAxisTickerDateTime::dateTimeToKey(QDateTime::fromMSecsSinceEpoch(csvlog.msecs.at(ranges.last().second)));
    plots.min_x = qMin(t0, t1);
    plots.max_x = qMax(t0, t1);
  }

  QVector<PlotSeries> series;

  foreach (QTableWidgetItem *plot, ui->FieldsTW->selectedItems()) {
    coords_t plotCoords;
    int plotColumn = plot->row() + 3; // Epoch, Date and Time first
    if (plotColumn >= csvlog.header.count()) continue;

    plotCoords.min_y = INVALID_MIN;
    plotCoords.max_y = INVALID_MAX;
    plotCoords.yaxis = firstLeft;
    plotCoords.name = plot->text();

    // the graph itself only gets a part of the data (reloadGraphData()),
    // but the axes are calculated from all the plotted rows
    double min_y, max_y;
    if (csvlog.minMax(plotColumn, ranges, min_y, max_y)) {
      plotCoords.min_y = min_y;
      plotCoords.max_y = max_y;
    }

    double range_inc = (plotCoords.max_y - plotCoords.min_y) / 100;
    if (range_inc == 0) range_inc = 1;
    plotCoords.max_y += range_inc;
    plotCoords.min_y -= range_inc;

    plots.coords.append(plotCoords);

    PlotSeries s;
    s.column = plotColumn;
    s.name = plotCoords.name;
    series.append(s);
  }

  if (series.isEmpty()) {
    removeAllGraphs();
    return;
  }

  yAxesRanges[firstLeft].min = plots.coords.at(0).min_y;
  yAxesRanges[firstLeft].max = plots.coords.at(0).max_y;
  for (int i = firstRight; i < AXES_LIMIT; i++) {
    yAxesRanges[i].min = INVALID_MIN;
    yAxesRanges[i].max = INVALID_MAX;
  }
  plots.tooManyRanges = false;

  for (int i = 1; i < plots.coords.size(); i++) {
    double actualRange = yAxesRanges[firstLeft].max - yAxesRanges[firstLeft].min;
    double thisRange = plots.coords.at(i).max_y - plots.coords.at(i).min_y;

    while (yAxesRanges[plots.coords.at(i).yaxis].max != INVALID_MAX &&
        (thisRange > actualRange * 1.3 || thisRange * 1.3 < actualRange ||
        plots.coords.at(i).min_y > yAxesRanges[plots.coords.at(i).yaxis].max ||
        plots.coords.at(i).max_y < yAxesRanges[plots.coords.at(i).yaxis].min)
      ) {

      if (!useCommonAxes) {
        switch (plots.coords[i].yaxis) {
          case firstLeft:
            plots.coords[i].yaxis = firstRight;
            break;
          case firstRight:
            plots.coords[i].yaxis = secondLeft;
            break;
          case secondLeft:
            plots.coords[i].yaxis = secondRight;
            break;
          case secondRight:
            plots.tooManyRanges = true;
            break;
          default:
            break;
        }
        if (plots.tooManyRanges) break;
      }

      actualRange = yAxesRanges[plots.coords.at(i).yaxis].max
        - yAxesRanges[plots.coords.at(i).yaxis].min;
    }

    if (plots.tooManyRanges) {
      break;
    } else {
      if (plots.coords.at(i).min_y < yAxesRanges[plots.coords.at(i).yaxis].min) {
        yAxesRanges[plots.coords.at(i).yaxis].min = plots.coords.at(i).min_y;
      }
      if (plots.coords.at(i).max_y > yAxesRanges[plots.coords.at(i).yaxis].max) {
        yAxesRanges[plots.coords.at(i).yaxis].max = plots.coords.at(i).max_y;
      }
    }
  }

  if (plots.tooManyRanges) {
    yAxesRanges[firstLeft].max = 101;
    yAxesRanges[firstLeft].min = -1;
    yAxesRanges[firstRight].max = INVALID_MAX;
    yAxesRanges[firstRight].min = INVALID_MIN;
    yAxesRanges[secondLeft].max = INVALID_MAX;
    yAxesRanges[secondLeft].min = INVALID_MIN;
    yAxesRanges[secondRight].max = INVALID_MAX;
    yAxesRanges[secondRight].min = INVALID_MIN;

    for (int i = 0; i < plots.coords.size(); i++) {
      plots.coords[i].yaxis = firstLeft;

      // values are scaled to 0..100 when the points are loaded (reloadGraphData())
      series[i].normalized = true;
      series[i].minY = plots.coords.at(i).min_y;
      series[i].factor = 100 / (plots.coords.at(i).max_y - plots.coords.at(i).min_y);
    }
  } else {
    for (int i = firstRight; i < AXES_LIMIT; i++) {
      if (yAxesRanges[i].max == INVALID_MAX) break;

      yAxesRatios[i] = (yAxesRanges[i].max - yAxesRanges[i].min) /
        (yAxesRanges[firstLeft].max - yAxesRanges[firstLeft].min);
    }
  }

  removeAllGraphs();

  xRangeSync = true;
  axisRect->axis(QCPAxis::atBottom)->setRange(plots.min_x, plots.max_x);
  xRangeSync = false;
  if (useCommonAxes) {
    auto [min, max] = this->GetMinMaxY();
    axisRect->axis(QCPAxis::atLeft)->setRange(min, max);
  } else {
    axisRect->axis(QCPAxis::atLeft)->setRange(yAxesRanges[firstLeft].min, yAxesRanges[firstLeft].max);
  }

  if (plots.tooManyRanges) {
    axisRect->axis(QCPAxis::atLeft)->setTickLabels(false);
  } else {
    axisRect->axis(QCPAxis::atLeft)->setTickLabels(true);
  }

  if (yAxesRanges[firstRight].max != INVALID_MAX) {
    axisRect->axis(QCPAxis::atRight)->setRange(yAxesRanges[firstRight].min,
      yAxesRanges[firstRight].max);
    axisRect->axis(QCPAxis::atRight)->setVisible(true);

    rightLegend->setVisible(true);

    if (yAxesRanges[secondLeft].max != INVALID_MAX) {
      axisRect->axis(QCPAxis::atLeft, 1)->setVisible(true);
      axisRect->axis(QCPAxis::atLeft, 1)->setRange(yAxesRanges[secondLeft].min,
        yAxesRanges[secondLeft].max);

      if (yAxesRanges[secondRight].max != INVALID_MAX) {
        axisRect->axis(QCPAxis::atRight, 1)->setVisible(true);
        axisRect->axis(QCPAxis::atRight, 1)->setRange(yAxesRanges[secondRight].min,
          yAxesRanges[secondRight].max);
      }
    }
  }

  for (int i = 0; i < plots.coords.size(); i++) {
    switch (plots.coords[i].yaxis) {
      case firstLeft:
        ui->customPlot->addGraph();
        if (yAxesRanges[secondLeft].max != INVALID_MAX) {
          ui->customPlot->graph(i)->setName(plots.coords.at(i).name + tr(" (L1)"));
        } else {
          ui->customPlot->graph(i)->setName(plots.coords.at(i).name);
        }
        ui->customPlot->legend->addItem(
          new QCPPlottableLegendItem(ui->customPlot->legend, ui->customPlot->graph(i)));
        break;
      case firstRight:
        ui->customPlot->addGraph(axisRect->axis(QCPAxis::atBottom),
          axisRect->axis(QCPAxis::atRight));
        if (yAxesRanges[secondRight].max != INVALID_MAX) {
          ui->customPlot->graph(i)->setName(plots.coords.at(i).name + tr(" (R1)"));
        } else {
          ui->customPlot->graph(i)->setName(plots.coords.at(i).name);
        }
        rightLegend->addItem(
          new QCPPlottableLegendItem(rightLegend, ui->customPlot->graph(i)));
        break;
      case secondLeft:
        ui->customPlot->addGraph(axisRect->axis(QCPAxis::atBottom),
          axisRect->axis(QCPAxis::atLeft, 1));
        ui->customPlot->graph(i)->setName(plots.coords.at(i).name + tr(" (L2)"));
        ui->customPlot->legend->addItem(
          new QCPPlottableLegendItem(ui->customPlot->legend, ui->customPlot->graph(i)));
        break;
      case secondRight:
        ui->customPlot->addGraph(axisRect->axis(QCPAxis::atBottom),
          axisRect->axis(QCPAxis::atRight, 1));
        ui->customPlot->graph(i)->setName(plots.coords.at(i).name + tr(" (R2)"));
        rightLegend->addItem(
          new QCPPlottableLegendItem(rightLegend, ui->customPlot->graph(i)));
        break;
      default:
        break;
    }

    //s.report("Legend");

    pen.setColor(colors.at(i % colors.size()));
    ui->customPlot->graph(i)->setPen(pen);
  }

  //s.report("Set graph");

  ui->customPlot->legend->setVisible(true);

  // points (at most kMaxPlotPoints per graph) of the visible time range are taken from csvlog
  plotSeries = series;
  plotHasSelection = hasLogSelection;
  plotRanges = ranges;
  reloadGraphData();

  ui->customPlot->replot();

  //s.report("Refresh graph");
}

void LogsDialog::yAxisChangeRanges(QCPRange range)
{
  if (axisRect->axis(QCPAxis::atRight)->visible()) {
    double lowerChange = (range.lower - yAxesRanges[firstLeft].min) *
      yAxesRatios[firstRight];
    double upperChange = (range.upper - yAxesRanges[firstLeft].max) *
      yAxesRatios[firstRight];

    yAxesRanges[firstRight].min += lowerChange;
    yAxesRanges[firstRight].max += upperChange;
    axisRect->axis(QCPAxis::atRight)->setRange(yAxesRanges[firstRight].min,
      yAxesRanges[firstRight].max);

    if (axisRect->axisCount(QCPAxis::atLeft) == 2) {
      lowerChange = (range.lower - yAxesRanges[firstLeft].min) *
        yAxesRatios[secondLeft];
      upperChange = (range.upper - yAxesRanges[firstLeft].max) *
        yAxesRatios[secondLeft];

      yAxesRanges[secondLeft].min += lowerChange;
      yAxesRanges[secondLeft].max += upperChange;
      axisRect->axis(QCPAxis::atLeft, 1)->setRange(yAxesRanges[secondLeft].min,
        yAxesRanges[secondLeft].max);

      if (axisRect->axisCount(QCPAxis::atRight) == 2) {
        lowerChange = (range.lower - yAxesRanges[firstLeft].min) *
          yAxesRatios[secondRight];
        upperChange = (range.upper - yAxesRanges[firstLeft].max) *
          yAxesRatios[secondRight];

        yAxesRanges[secondRight].min += lowerChange;
        yAxesRanges[secondRight].max += upperChange;
        axisRect->axis(QCPAxis::atRight, 1)->setRange(yAxesRanges[secondRight].min,
          yAxesRanges[secondRight].max);
      }
    }

    yAxesRanges[firstLeft].min = range.lower;
    yAxesRanges[firstLeft].max = range.upper;
  }
}


void LogsDialog::addMaxAltitudeMarker(const coords_t & c, QCPGraph * graph) {
  // find max altitude
  int positionIndex = 0;
  double maxAlt = -100000;

  for(int i=0; i<c.x.count(); ++i) {
    double alt = c.y.at(i);
    if (alt > maxAlt) {
      maxAlt = alt;
      positionIndex = i;
      // qDebug() << "max alt: " << maxAlt << "@" << result;
    }
  }
  // qDebug() << "max alt: " << maxAlt << "@" << positionIndex;

  // add max altitude marker
  tracerMaxAlt = new QCPItemTracer(ui->customPlot);
  tracerMaxAlt->setGraph(graph);
  tracerMaxAlt->setInterpolating(true);
  tracerMaxAlt->setStyle(QCPItemTracer::tsSquare);
  tracerMaxAlt->setPen(QPen(Qt::blue));
  tracerMaxAlt->setBrush(Qt::NoBrush);
  tracerMaxAlt->setSize(7);
  tracerMaxAlt->setGraphKey(c.x.at(positionIndex));
  tracerMaxAlt->updatePosition();
}

void LogsDialog::countNumberOfThrows(const coords_t & c, QCPGraph * graph)
{
#if 0
  // find all launches
  // TODO
  double startTime = c.x.at(0);

  for(int i=0; i<c.x.count(); ++i) {
    double alt = c.y.at(i);
    double time = c.x.at(i);
  }
#endif
}

void LogsDialog::addCursor(QCPItemTracer ** cursor, QCPGraph * graph, const QColor & color) {
  QCPItemTracer * c = new QCPItemTracer(ui->customPlot);
  c->setGraph(graph);
  c->setInterpolating(false);
  c->setStyle(QCPItemTracer::tsCrosshair);
  QPen pen(color);
  pen.setStyle(Qt::DashLine);
  c->setPen(pen);
  c->setBrush(color);
  c->setSize(7);
  c->setVisible(false);
  *cursor = c;
}

void LogsDialog::addCursorLine(QCPItemStraightLine ** line, QCPGraph * graph, const QColor & color) {
  QCPItemStraightLine * l = new QCPItemStraightLine(ui->customPlot);
  l->point1->setParentAnchor(cursorA->position);
  l->point2->setParentAnchor(cursorB->position);
  QPen pen(color);
  pen.setStyle(Qt::DashLine);
  l->setPen(pen);
  l->setVisible(false);
  *line = l;
}

