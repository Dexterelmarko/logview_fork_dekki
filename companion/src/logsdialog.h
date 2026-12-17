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

#pragma once

#include <QtCore>
#include <QDialog>
#include "qcustomplot.h"

#include <QList>
#include <QStringList>
// #include "logdata.h"

#include <QDate>
#include <QDateTime>
#include <QPair>
#include <QStringList>
#include <QTime>
#include <QVector>
#include <algorithm>
#include <cmath>

class CsvWorker;
class LogTableModel;
class QThread;
class QTimer;
class QProgressBar;
class QLabel;

#define INVALID_MIN 999999
#define INVALID_MAX -999999

#define CPN_STR_APP_NAME "Log_Isolated_test1"
#define CPN_STR_TTL_ERROR "Error"

typedef QPair<int, int> RowRange;          // first row, last row (inclusive)
typedef QVector<RowRange> RowRanges;       // sorted, not overlapping

// One data column (file columns 3...). The type is detected on the first data row:
// numeric columns are stored as double (NaN if a value can not be parsed),
// all other columns are stored as QString.
struct LogColumn
{
    QString name;
    bool numeric = false;
    QVector<double> num;      // used if numeric
    QVector<QString> str;     // used if !numeric
};

struct LogData
{
    QStringList header;           // "MSecsSinceEpoch", "Date", "Time", data columns...
    QVector<qint64> msecs;        // date + time as msecs since epoch (local time)
    QVector<QDate> date;
    QVector<QTime> time;          // with milliseconds
    QVector<LogColumn> cols;      // header index 3...

    int rowCount() const { return msecs.size(); }
    bool isEmpty() const { return msecs.isEmpty(); }

    void clear()
    {
        header.clear();
        msecs.clear();
        date.clear();
        time.clear();
        cols.clear();
    }

    // appends rows of another LogData with the same columns
    void append(const LogData &o)
    {
        if (header.isEmpty()) {
            header = o.header;
            cols.resize(o.cols.size());
            for (int i = 0; i < o.cols.size(); i++) {
                cols[i].name = o.cols.at(i).name;
                cols[i].numeric = o.cols.at(i).numeric;
            }
        }
        msecs += o.msecs;
        date += o.date;
        time += o.time;
        for (int i = 0; i < cols.size() && i < o.cols.size(); i++) {
            cols[i].num += o.cols.at(i).num;
            cols[i].str += o.cols.at(i).str;
        }
    }

    // value as number (strings are converted like QString::toDouble(): 0 if not a number)
    double value(int tableCol, int row) const
    {
        const LogColumn &c = cols.at(tableCol - 3);
        return c.numeric ? c.num.at(row) : c.str.at(row).toDouble();
    }

    // text of a cell (what the table shows)
    QString text(int tableCol, int row) const
    {
        switch (tableCol) {
        case 0: return QString::number(msecs.at(row));
        case 1: return date.at(row).toString("yyyy-MM-dd");
        case 2: return time.at(row).toString("HH:mm:ss.zzz");
        default: {
            const LogColumn &c = cols.at(tableCol - 3);
            if (c.numeric) {
                const double v = c.num.at(row);
                return std::isnan(v) ? QString() : QString::number(v, 'g', 15);
            }
            return c.str.at(row);
        }
        }
    }

    // one record as list of strings, same layout as the old csvlog rows
    QStringList rowStrings(int row) const
    {
        QStringList r;
        for (int c = 0; c < header.count(); c++) r << text(c, row);
        return r;
    }

    // header + all records as strings (used by the GPS/KML export only)
    QList<QStringList> toStringRows() const
    {
        QList<QStringList> r;
        r.reserve(rowCount() + 1);
        r.append(header);
        for (int i = 0; i < rowCount(); i++) r.append(rowStrings(i));
        return r;
    }

    // first row whose time is >= ms / first row whose time is > ms (records are chronological)
    int lowerBoundMs(qint64 ms) const { return int(std::lower_bound(msecs.constBegin(), msecs.constEnd(), ms) - msecs.constBegin()); }
    int upperBoundMs(qint64 ms) const { return int(std::upper_bound(msecs.constBegin(), msecs.constEnd(), ms) - msecs.constBegin()); }

    // min/max of a column over the given rows; false if there is no valid value
    bool minMax(int tableCol, const RowRanges &ranges, double &minY, double &maxY) const
    {
        bool found = false;
        const LogColumn &c = cols.at(tableCol - 3);
        for (const RowRange &r : ranges) {
            for (int i = r.first; i <= r.second; i++) {
                const double y = c.numeric ? c.num.at(i) : c.str.at(i).toDouble();
                if (std::isnan(y)) continue;
                if (!found) {
                    minY = maxY = y;
                    found = true;
                } else {
                    if (y < minY) minY = y;
                    if (y > maxY) maxY = y;
                }
            }
        }
        return found;
    }

    // Picks the rows to be drawn: all rows if there are <= maxPoints of them, otherwise
    // min/max decimation (the lowest and the highest value of each of maxPoints/2 buckets),
    // so peaks are never lost. 'total' is the number of rows in 'segs'.
    void decimate(int tableCol, const RowRanges &segs, qint64 total, int maxPoints, QVector<int> &out) const
    {
        out.clear();
        if (total <= 0) return;

        const LogColumn &c = cols.at(tableCol - 3);
        auto val = [&c](int r) { return c.numeric ? c.num.at(r) : c.str.at(r).toDouble(); };

        if (total <= maxPoints) {
            out.reserve(int(total));
            for (const RowRange &s : segs)
                for (int r = s.first; r <= s.second; r++)
                    if (!std::isnan(val(r))) out.append(r);
            return;
        }

        const int buckets = qMax(1, maxPoints / 2);
        const double factor = double(buckets) / double(total);
        out.reserve(buckets * 2);

        qint64 v = 0;
        int curBucket = -1;
        int minRow = -1, maxRow = -1;
        double minV = 0, maxV = 0;

        auto flush = [&]() {
            if (minRow < 0) return;
            if (minRow == maxRow) {
                out.append(minRow);
            } else if (minRow < maxRow) {
                out.append(minRow);
                out.append(maxRow);
            } else {
                out.append(maxRow);
                out.append(minRow);
            }
            minRow = maxRow = -1;
        };

        for (const RowRange &s : segs) {
            for (int r = s.first; r <= s.second; r++, v++) {
                int b = int(double(v) * factor);
                if (b >= buckets) b = buckets - 1;
                if (b != curBucket) {
                    flush();
                    curBucket = b;
                }
                const double y = val(r);
                if (std::isnan(y)) continue;
                if (minRow < 0) {
                    minRow = maxRow = r;
                    minV = maxV = y;
                } else {
                    if (y < minV) { minV = y; minRow = r; }
                    if (y > maxV) { maxV = y; maxRow = r; }
                }
            }
        }
        flush();
    }
};

// description of one plotted series: the graph only holds a decimated view of the column
struct PlotSeries
{
    int column = 0;           // table-space column index
    QString name;
    bool normalized = false;  // "too many ranges" mode: y = factor * (value - minY)
    double minY = 0;
    double factor = 1;
};


namespace Ui {
  class LogsDialog;
}

class LogTableModel : public QAbstractTableModel
{
public:
  explicit LogTableModel(const LogData *data, QObject *parent = nullptr) :
      QAbstractTableModel(parent), m_data(data) {}

  int rowCount(const QModelIndex &parent = QModelIndex()) const override
  {
      return parent.isValid() ? 0 : m_rows;
  }

  int columnCount(const QModelIndex &parent = QModelIndex()) const override
  {
      return parent.isValid() ? 0 : m_data->header.count();
  }

  QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override
  {
      if (role != Qt::DisplayRole || !index.isValid() || index.row() >= m_rows) return QVariant();
      return m_data->text(index.column(), index.row());
  }

  QVariant headerData(int section, Qt::Orientation orientation, int role = Qt::DisplayRole) const override
  {
      if (orientation == Qt::Horizontal) {
          if (role == Qt::DisplayRole && section >= 0 && section < m_data->header.count())
              return m_data->header.at(section);
          return QVariant();
      }
      return QAbstractTableModel::headerData(section, orientation, role);
  }

  // call before the underlying LogData is replaced, and endReset() after that
  void beginReset() { beginResetModel(); m_rows = 0; }
  void endReset() { endResetModel(); }

  // call after rows were appended to the underlying LogData
  void syncRows()
  {
      const int n = m_data->rowCount();
      if (n > m_rows) {
          beginInsertRows(QModelIndex(), m_rows, n - 1);
          m_rows = n;
          endInsertRows();
      }
  }

private:
  const LogData *m_data;
  int m_rows = 0;
};

class LogsDialog : public QDialog
{
  Q_OBJECT

  enum yaxes_t {
    firstLeft = 0,
    firstRight,
    secondLeft,
    secondRight,
    AXES_LIMIT // = 4
  };

  struct coords_t {
    QVector<double> x, y;
    double min_y;
    double max_y;
    yaxes_t yaxis;
    QString name;
  };

  struct minMax_t {
    double min;
    double max;
  };

  struct plotsCollection {
    QVarLengthArray<coords_t> coords;
    double min_x;
    double max_x;
    bool tooManyRanges;
  };

public:
  explicit LogsDialog(QWidget *parent = 0);
  ~LogsDialog();

private slots:
  void titleDoubleClicked(QMouseEvent *evt);
  void axisLabelDoubleClick(QCPAxis* axis, QCPAxis::SelectablePart part);
  void legendDoubleClick(QCPLegend* legend, QCPAbstractLegendItem* item);
  void selectionChanged();
  void mousePress(QMouseEvent * event);
  void mouseWheel();
  void removeAllGraphs();
  void plotLogs();
  void fileOpen();
  void saveSession();
  void sessionsCurrentIndexChanged(int index);
  void mapsButtonClicked();
  void yAxisChangeRanges(QCPRange range);
  std::pair<double, double> GetMinMaxY() const;

  void cancelCsvParse();
  void onCsvBatch(const LogData &batch);
  void onCsvProgress(qint64 bytesDone, qint64 bytesTotal);
  void onCsvFinished(bool ok, int errors, int lines, bool canceled);
  void onPlotTimer();
  void xAxisRangeChanged(const QCPRange &range);
  void onGraphReloadTimer();

private:
  LogData csvlog;
  Ui::LogsDialog *ui;
  QCPAxisRect *axisRect;
  QCPLegend *rightLegend;
  bool plotLock;
  QString logFilename;

  QVarLengthArray<Qt::GlobalColor> colors;
  QPen pen;

  double yAxesRatios[AXES_LIMIT];
  minMax_t yAxesRanges[AXES_LIMIT];

  QCPItemTracer * tracerMaxAlt;
  QCPItemTracer * cursorA;
  QCPItemTracer * cursorB;
  QCPItemStraightLine * cursorLine;

  // bool cvsFileParse();
  QList<QStringList> filterGePoints(const QList<QStringList> & input);
  void exportToGoogleEarth();
  QDateTime getRecordTimeStamp(int index);
  QString generateDuration(const QDateTime & start, const QDateTime & end);
  void setFlightSessions();

  void addMaxAltitudeMarker(const coords_t & c, QCPGraph * graph);
  void countNumberOfThrows(const coords_t & c, QCPGraph * graph);
  void addCursor(QCPItemTracer ** cursor, QCPGraph * graph, const QColor & color);
  void addCursorLine(QCPItemStraightLine ** line, QCPGraph * graph, const QColor & color);
  void placeCursor(double x, bool second);
  QString formatTimeDelta(double timeDelta);
  void updateCursorsLabel();

  void startCsvParse(const QString &fileName);
  void prepareTablesForCsv(const LogData &first);
  void adjustLogTableColumns();
  RowRanges selectedRowRanges() const;
  void reloadGraphData();

  QThread      *csvThread         = nullptr;
  CsvWorker    *csvWorker         = nullptr;
  QDialog      *progressDlg       = nullptr;
  QProgressBar *progressBar       = nullptr;
  QLabel       *progressLabel     = nullptr;
  QLabel       *progressRowsLabel = nullptr;
  QTimer       *plotTimer         = nullptr;
  QTimer       *graphReloadTimer  = nullptr;
  LogTableModel *logModel         = nullptr;
  bool          csvFirstBatch     = true;
  bool          plotDirty         = false;
  int           plotInterval      = 200;
  QVector<PlotSeries> plotSeries;              // what is currently drawn
  RowRanges     plotRanges;
  bool          plotHasSelection  = false;
  bool          xRangeSync        = false;
};


class CsvWorker : public QObject
{
    Q_OBJECT

public:
    explicit CsvWorker(const QString &fileName) : m_fileName(fileName) {}

    // thread safe, may be called from the GUI thread at any time
    void cancel() { m_abort.store(true, std::memory_order_relaxed); }
    // called by the GUI thread after it has processed one batch
    void batchConsumed() { m_pending.fetch_sub(1, std::memory_order_relaxed); }

public slots:
    void process();

signals:
    void batchReady(const LogData &batch);
    void progress(qint64 bytesDone, qint64 bytesTotal);
    void parsingFinished(bool ok, int errors, int lines, bool canceled);

private:
    QString m_fileName;
    std::atomic<bool> m_abort{false};
    std::atomic<int> m_pending{0};
};


