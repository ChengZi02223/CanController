#include "QWavePlotWithLegendWidget.h"
#include <QPixmap>
#include <QPainter>
#include <QHBoxLayout>
#include <QDebug>
#include <QDoubleValidator>

QWavePlotWithLegendWidget::QWavePlotWithLegendWidget(QWidget *parent)
    : QWidget(parent)
{
    m_mainLayout = new QVBoxLayout(this);
    m_mainLayout->setContentsMargins(0, 0, 0, 0);
    m_mainLayout->setSpacing(2);

    m_left_max_y = new QLineEdit("10000.00", this);
    m_left_max_y->setFixedWidth(100);
    QDoubleValidator* val = new QDoubleValidator(m_left_max_y);
    val->setRange(-100000.0, 100000.0);   
    val->setDecimals(2);                
    val->setNotation(QDoubleValidator::StandardNotation); 
    val->setLocale(QLocale::C);           
    m_left_max_y->setValidator(val);
    m_left_max_y->setAlignment(Qt::AlignCenter);

    m_right_max_y = new QLineEdit("1000.00", this);
    m_right_max_y->setFixedWidth(100);
    QDoubleValidator* val2 = new QDoubleValidator(m_right_max_y);
    val2->setRange(-100000.0,100000.0);
    val2->setDecimals(2);
    val2->setNotation(QDoubleValidator::StandardNotation);
    val2->setLocale(QLocale::C);
    m_right_max_y->setValidator(val2);
    m_right_max_y->setAlignment(Qt::AlignCenter);

    QHBoxLayout *layout = new QHBoxLayout();
    layout->addWidget(m_left_max_y);
    layout->addStretch();
    layout->addWidget(m_right_max_y);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(2);
    m_mainLayout->addLayout(layout);

    // 绘图控件
    m_plot = new QWavePlotWidget(this);
    m_mainLayout->addWidget(m_plot, 1); // 绘图区域占满剩余高度

    // 图例容器
    m_legendContainer = new QWidget();
    m_legendFlowLayout = new FlowLayout(m_legendContainer, 2, 10, 4);
    m_legendContainer->setMaximumHeight(90);
    m_mainLayout->addWidget(m_legendContainer);
    connect(m_plot, &QWavePlotWidget::sigCurveFirstData,
            this, &QWavePlotWithLegendWidget::refreshLegend);
        
    // 用户手动改 QLineEdit → 更新 floor
    connect(m_left_max_y, &QLineEdit::textChanged, this, [this](const QString& text){
        double v = text.toDouble();
        if (v > 0.0)
            m_plot->setLeftYMaxFloor(v);
    });
    connect(m_right_max_y, &QLineEdit::textChanged, this, [this](const QString& text){
        double v = text.toDouble();
        if (v > 0.0)
            m_plot->setRightYMaxFloor(v);
    });

    // 数据超限 → 自动回填 QLineEdit，用 QSignalBlocker 避免再次触发 textChanged
    connect(m_plot, &QWavePlotWidget::sigLeftYMaxChanged, this, [this](double v){
        QSignalBlocker blocker(m_left_max_y);
        m_left_max_y->setText(QString::number(v, 'f', 2));
    });
    connect(m_plot, &QWavePlotWidget::sigRightYMaxChanged, this, [this](double v){
        QSignalBlocker blocker(m_right_max_y);
        m_right_max_y->setText(QString::number(v, 'f', 2));
    });
    setLeftYRange(0, 10000.00);
    setRightYRange(0, 1000.00);
    // 初始值（= 初始 floor）
    m_plot->setLeftYMaxFloor(10000.00);
    m_plot->setRightYMaxFloor(1000.00);
    m_plot->setAutoY(true);
}

void QWavePlotWithLegendWidget::clearAllLegendItems()
{
    for (auto& item : m_legendItems)
    {
        m_legendFlowLayout->removeWidget(item.groupWidget);
        delete item.groupWidget; //删除父容器，内部checkbox/label全部自动析构
    }
    m_legendItems.clear();
}

LegendItem QWavePlotWithLegendWidget::createLegendItem(int curveIdx)
{
    LegendItem item;
    item.curveIndex = curveIdx;

    QString curveName = m_plot->curveName(curveIdx);
    QPen curvePen = m_plot->curvePen(curveIdx);
    bool curveVis = m_plot->isCurveVisible(curveIdx);

    // ===== 关键：每组先包一个容器widget，内部用QHBoxLayout，内部统一垂直居中 =====
    item.groupWidget = new QWidget(m_legendContainer);
    QHBoxLayout* groupLayout = new QHBoxLayout(item.groupWidget);
    groupLayout->setContentsMargins(0,0,0,0);
    groupLayout->setSpacing(6);
    groupLayout->setAlignment(Qt::AlignVCenter); // !!!组内所有控件强制垂直居中

    // 1. CheckBox
    item.checkBox = new QCheckBox(curveName, m_legendContainer);
    item.checkBox->setChecked(curveVis);
    connect(item.checkBox, &QCheckBox::toggled, this, [=](bool checked){
        m_plot->setCurveVisible(curveIdx, checked);
    });

    // 2. 彩色线段Label：生成固定长度彩色横线Pixmap
    item.lineLabel = new QLabel(item.groupWidget);
    const int pixW = 26;
    const int pixH = 8; // 把pixmap整体加高，给垂直居中留空间
    QPixmap linePix(pixW, pixH);
    linePix.fill(Qt::transparent);
    QPainter p(&linePix);
    p.setRenderHint(QPainter::Antialiasing);
    p.setPen(curvePen);
    int midY = pixH / 2;
    p.drawLine(0, midY, pixW, midY);
    item.lineLabel->setPixmap(linePix);
    item.lineLabel->setFixedSize(pixW, pixH);
    item.lineLabel->setAlignment(Qt::AlignVCenter);

    groupLayout->addWidget(item.checkBox);
    groupLayout->addWidget(item.lineLabel);
    groupLayout->addStretch(1); 
    m_legendFlowLayout->addWidget(item.groupWidget);

    return item;
}

void QWavePlotWithLegendWidget::refreshLegend()
{
    clearAllLegendItems();

    int curveCount = m_plot->curveCount();
    for (int i = 0; i < curveCount; ++i)
    {
        // 关键：仅曲线存在数据点时才生成图例
        bool hasData = !m_plot->getCurvePoints(i).isEmpty();
        if (!hasData)
            continue;

        if (!isCurveVisible(i))
            continue;
        LegendItem newItem = createLegendItem(i);
        m_legendItems.append(newItem);
    }
}

// ====================== 透传绘图控件接口 ======================
void QWavePlotWithLegendWidget::setupAxis(const AxisConfig &cfg)
{
    m_plot->setupAxis(cfg);
}

void QWavePlotWithLegendWidget::updateAxis(AxisName name, QString label, AxisUnit unit) {
    m_plot->updateAxis(name, label, unit);
}

int QWavePlotWithLegendWidget::addCurve(const QString &name, const QPen &pen, bool useRightY, WaveCurveType type, bool visible)
{
    int idx = m_plot->addCurve(name, pen, useRightY, type, visible);
    refreshLegend(); // 新增曲线刷新图例
    return idx;
}

int QWavePlotWithLegendWidget::addCurve(WaveCurve curve){
    int idx = m_plot->addCurve(curve);
    refreshLegend(); // 新增曲线刷新图例
    return idx;
}

void QWavePlotWithLegendWidget::appendData(int curveIndex, double time, double value)
{
    m_plot->appendData(curveIndex, time, value);
    // refreshLegend(); // 写入数据后刷新，自动生成图例
}

void QWavePlotWithLegendWidget::appendData(int side, WaveCurveType type, double time, double value) {
    m_plot->appendData(side, type, time, value);
}

void QWavePlotWithLegendWidget::appendDataByType(WaveCurveType type, double time, double value) {
    m_plot->appendDataByType(type, time, value);
}

void QWavePlotWithLegendWidget::setMaxPointCount(int cnt)
{
    m_plot->setMaxPointCount(cnt);
}

void QWavePlotWithLegendWidget::setTimeWindow(double sec)
{
    m_plot->setTimeWindow(sec);
}

void QWavePlotWithLegendWidget::clearAll()
{
    m_plot->clearAll();
    refreshLegend(); // 清空所有数据，销毁全部图例
}

void QWavePlotWithLegendWidget::setLeftYRange(double min, double max)
{
    m_plot->setLeftYRange(min, max);
}

void QWavePlotWithLegendWidget::setRightYRange(double min, double max)
{
    m_plot->setRightYRange(min, max);
}

void QWavePlotWithLegendWidget::setAutoY(bool enable)
{
    m_plot->setAutoY(enable);
}

void QWavePlotWithLegendWidget::setCurveVisible(int curveIndex, bool visible)
{
    m_plot->setCurveVisible(curveIndex, visible);
    refreshLegend();
}

bool QWavePlotWithLegendWidget::isCurveVisible(int curveIndex) const
{
    return m_plot->isCurveVisible(curveIndex);
}

void QWavePlotWithLegendWidget::setAllCurveVisible(bool visible)
{
    m_plot->setAllCurveVisible(visible);
    refreshLegend();
}

void QWavePlotWithLegendWidget::showCurveType(bool use_right, WaveCurveType type) {
    m_plot->showCurveType(use_right, type);
    refreshLegend();
}

void QWavePlotWithLegendWidget::tryRefreshLegend()
{
    refreshLegend();
}

void QWavePlotWithLegendWidget::markGapAllCurves() {
    m_plot->markGapAllCurves();
}

void QWavePlotWithLegendWidget::appendMarker(double time, const QString& label) {
    m_plot->appendMarker(time, label);
}

void QWavePlotWithLegendWidget::clearMarkers() {
    m_plot->clearMarkers();
}

void QWavePlotWithLegendWidget::setLeftYMaxFloor(double maxClamp)
{
    m_plot->setLeftYMaxFloor(maxClamp);
    if (m_left_max_y)
    {
        m_left_max_y->blockSignals(true);
        m_left_max_y->setText(QString::number(maxClamp, 'f', 2));
        m_left_max_y->blockSignals(false);
    }
}

void QWavePlotWithLegendWidget::setRightYMaxFloor(double maxClamp)
{
    m_plot->setRightYMaxFloor(maxClamp);
    if (m_right_max_y)
    {
        m_right_max_y->blockSignals(true);
        m_right_max_y->setText(QString::number(maxClamp, 'f', 2));
        m_right_max_y->blockSignals(false);
    }
}

void QWavePlotWithLegendWidget::setOnOpening(bool opening) {
    m_plot->setOnOpening(opening);
    // 进入/退出开度模式会批量修改曲线 visible，图例需要同步刷新
    tryRefreshLegend();
    if (opening) {
        // 进入开度模式：输入框显示100并置灰禁用（blockSignals防止触发textChanged改floor）
        if (m_left_max_y) {
            m_left_max_y->blockSignals(true);
            m_left_max_y->setText(QString::number(100.0, 'f', 2));
            m_left_max_y->blockSignals(false);
            m_left_max_y->setDisabled(true);
        }
        if (m_right_max_y) {
            m_right_max_y->blockSignals(true);
            m_right_max_y->setText(QString::number(100.0, 'f', 2));
            m_right_max_y->blockSignals(false);
            m_right_max_y->setDisabled(true);
        }
    } else {
        // 退出开度模式：恢复可编辑，并把显示值同步回 floor（实际量程已由m_plot恢复）
        if (m_left_max_y) {
            m_left_max_y->setEnabled(true);
            m_left_max_y->blockSignals(true);
            m_left_max_y->setText(QString::number(m_plot->leftYMaxFloor(), 'f', 2));
            m_left_max_y->blockSignals(false);
        }
        if (m_right_max_y) {
            m_right_max_y->setEnabled(true);
            m_right_max_y->blockSignals(true);
            m_right_max_y->setText(QString::number(m_plot->rightYMaxFloor(), 'f', 2));
            m_right_max_y->blockSignals(false);
        }
    }
}

void QWavePlotWithLegendWidget::setYAxisVisible(int side, bool visible) {
    m_plot->setYAxisVisible(side, visible);
}

void QWavePlotWithLegendWidget::setTargetOpening1(double v) {
    m_plot->setTargetOpening1(v);
}

void QWavePlotWithLegendWidget::setTargetOpening2(double v) {
    m_plot->setTargetOpening2(v);
}

double QWavePlotWithLegendWidget::targetOpening1() const {
    return m_plot->targetOpening1();
}

double QWavePlotWithLegendWidget::targetOpening2() const {
    return m_plot->targetOpening2();
}