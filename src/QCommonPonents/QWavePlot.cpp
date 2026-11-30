#include "QWavePlot.h"
#include <algorithm>
#include <cmath>
#include <QFont>
#include <QWheelEvent>
#include <QDebug>

inline QString GetAxisUnit(AxisUnit unit) {
    switch (unit)
    {
    case AxisUnit::kmA:
        return QString("(mA)");
    case AxisUnit::kmm:
        return QString("(mm)");
    case AxisUnit::kms:
        return QString("(ms)");
    case AxisUnit::ks:
        return QString("(s)");
    case AxisUnit::kp:
        return QString("(%)");
    default:
        return QString();
    }
}

QWavePlotWidget::QWavePlotWidget(QWidget *parent)
    : QWidget(parent), m_viewTimeOffset(0.0), m_followLatest(true)
{
    setBackgroundRole(QPalette::Base);
    setAutoFillBackground(true);
    // 十字准线：不需要按下鼠标也要能收到 mouseMoveEvent
    setMouseTracking(true);
}

QVector<WaveDataPoint> QWavePlotWidget::getCurvePoints(int idx) const
{
    if (idx < 0 || idx >= m_curves.size())
        return {};
    return m_curves[idx].points;
}

void QWavePlotWidget::setupAxis(const AxisConfig &cfg)
{
    m_axisCfg = cfg;
    update();
}

void QWavePlotWidget::updateAxis(AxisName name, QString label, AxisUnit unit) {
    switch(name) {
        case AxisName::kLeftY:
            m_axisCfg.left_y = label;
            m_axisCfg.left_y_unit = unit;
            break;
        case AxisName::kRightY:
            m_axisCfg.right_y = label;
            m_axisCfg.right_y_unit = unit;
            break;
        case AxisName::kBottomX:
            m_axisCfg.bottom_x = label;
            m_axisCfg.bottom_x_unit = unit;
            break;  
        default:
            break;     
    }
    update();
}


// 废弃
int QWavePlotWidget::addCurve(const QString &name, const QPen &pen, bool useRightY, WaveCurveType type, bool visible)
{
    WaveCurve c;
    c.name = name;
    c.pen = pen;
    c.useRightY = useRightY;
    c.visible = visible;
    c.type = type;
    m_curves.append(c);
    update();
    return m_curves.size()-1;
}

int QWavePlotWidget::addCurve(WaveCurve curve) {
    m_curves.append(curve);
    update();
    return m_curves.size()-1;
}

QString QWavePlotWidget::curveName(int idx) const
{
    if(idx <0 || idx >= m_curves.size()) return "";
    return m_curves[idx].name;
}

QPen QWavePlotWidget::curvePen(int idx) const
{
    if(idx <0 || idx >= m_curves.size()) return QPen(Qt::black);
    return m_curves[idx].pen;
}

void QWavePlotWidget::appendData(int curveIndex, double time, double value)
{
    if(curveIndex <0 || curveIndex >= m_curves.size()) return;
    // 上一数据段的残留帧（beginNewSession 界限之前）：直接丢弃，
    // 否则新段开头会接着上一次结束的值画
    if (time < m_sessionStartT) return;
    auto& curve = m_curves[curveIndex];
    bool wasEmpty = curve.points.isEmpty();
    WaveDataPoint pt(time, value);
    pt.session = m_sessionId;
    // 记录该采样时刻所属阀侧的开度/实时位移/实际电流，供各X轴模式作横坐标
    if (curve.side >= 1 && curve.side <= 2) {
        pt.xref     = m_sideOpening[curve.side];
        pt.xrefDisp = m_sideDisp[curve.side];
        pt.xrefCurr = m_sideCurr[curve.side];
    }
    curve.points.push_back(pt);
    while(curve.points.size() > m_maxPoints)
    {
        curve.points.removeFirst();
    }
    if (wasEmpty && !curve.points.isEmpty())
    {
        emit sigCurveFirstData(curveIndex);
    }
    update();
}

void QWavePlotWidget::appendData(int side, WaveCurveType type, double time, double value) {
    // 上一数据段的残留帧：直接丢弃
    if (time < m_sessionStartT) return;
    for(int idx=0; idx<m_curves.size(); idx++) {
        auto& curr_c = m_curves[idx];
        if(curr_c.side == side && curr_c.type == type){
            bool wasEmpty = curr_c.points.isEmpty();
            WaveDataPoint pt(time, value);
            pt.session = m_sessionId;
            if (side >= 1 && side <= 2) {
                pt.xref     = m_sideOpening[side];
                pt.xrefDisp = m_sideDisp[side];
                pt.xrefCurr = m_sideCurr[side];
            }
            curr_c.points.push_back(pt);
            if (wasEmpty && !curr_c.points.isEmpty()) {
                emit sigCurveFirstData(idx); //正确：发射当前曲线idx
            }
        }
    }
    update();
}

void QWavePlotWidget::appendDataByType(WaveCurveType type, double time, double value) {
    // 上一数据段的残留帧：直接丢弃
    if (time < m_sessionStartT) return;
    for(int idx=0; idx<m_curves.size(); idx++) {
        auto& curr_c = m_curves[idx];
        if(curr_c.type != type) continue;
        bool wasEmpty = curr_c.points.isEmpty();
        WaveDataPoint pt(time, value);
        pt.session = m_sessionId;
        if (curr_c.side >= 1 && curr_c.side <= 2) {
            pt.xref     = m_sideOpening[curr_c.side];
            pt.xrefDisp = m_sideDisp[curr_c.side];
            pt.xrefCurr = m_sideCurr[curr_c.side];
        }
        curr_c.points.push_back(pt);
        while(curr_c.points.size() > m_maxPoints)
        {
            curr_c.points.removeFirst();
        }
        if (wasEmpty && !curr_c.points.isEmpty()) {
            emit sigCurveFirstData(idx);
        }
    }
    update();
}

void QWavePlotWidget::setMaxPointCount(int cnt)
{
    m_maxPoints = cnt;
}

void QWavePlotWidget::setTimeWindow(double sec)
{
    m_timeWindow = sec;
}

void QWavePlotWidget::clearAll()
{
    for(int i = 0; i < m_curves.size(); ++i)
    {
        m_curves[i].points.clear();
        // 可见性恢复为"当前轴选择"的类型（showCurveType 记录），而不是
        // 编译期默认值——否则用户切换轴类型后按清除，曲线会退回默认的
        // PWM/实时位移，与下拉框显示的选择脱节（现场反馈的问题）。
        // 初始状态下 m_leftSelType/m_rightSelType 与默认可见曲线一致，
        // 行为不变。
        if (m_curves[i].useRightY)
            m_curves[i].visible = (m_curves[i].type == m_rightSelType);
        else
            m_curves[i].visible = (m_curves[i].type == m_leftSelType);
    }
    m_markers.clear();
    // 清除后无旧数据可残留：解除段时间界限，否则清除后 m_time 归零的
    // 新点会被"早于界限"误丢，曲线长时间画不出来
    m_sessionStartT = -1e20;
    update();
// 清空数据同时重置滚动偏移、恢复自动跟随
    m_viewTimeOffset = 0.0;
    m_followLatest = true;
    update();
}

void QWavePlotWidget::setLeftYRange(double min, double max)
{
    m_autoY = false;
    m_leftYMin = min;
    m_leftYMax = max;
    update();
}

void QWavePlotWidget::setRightYRange(double min, double max)
{
    m_autoY = false;
    m_rightYMin = min;
    m_rightYMax = max;
    update();
}

void QWavePlotWidget::setAutoY(bool enable)
{
    m_autoY = enable;
    update();
}

void QWavePlotWidget::setCurveVisible(int curveIndex, bool visible)
{
    if(curveIndex >=0 && curveIndex < m_curves.size())
    {
        m_curves[curveIndex].visible = visible;
        update();
    }
}

bool QWavePlotWidget::isCurveVisible(int curveIndex) const
{
    if(curveIndex <0 || curveIndex >= m_curves.size())
        return false;
    return m_curves[curveIndex].visible;
}

void QWavePlotWidget::setAllCurveVisible(bool visible)
{
    for(auto& crv : m_curves)
        crv.visible = visible;
    update();
}

void QWavePlotWidget::showCurveType(bool use_right, WaveCurveType type) {
    // 记录当前轴选中的类型，供 clearAll 恢复可见性时使用
    if (use_right) {
        m_rightSelType = type;
    } else {
        m_leftSelType = type;
    }
    for(auto& crv : m_curves) {
        if(crv.useRightY != use_right) {
            continue;
        }
        crv.visible = crv.type == type;
    }
    update();
}

void QWavePlotWidget::setXAxisOpening(bool enable) {
    m_xMode = enable ? XAxisMode::kOpening : XAxisMode::kTime;
    update();
}

void QWavePlotWidget::setXAxisMode(XAxisMode mode) {
    m_xMode = mode;
    update();
}

void QWavePlotWidget::setSideRefValues(int side, double opening, double disp, double curr) {
    if (side >= 1 && side <= 2) {
        m_sideOpening[side] = opening;
        m_sideDisp[side]    = disp;
        m_sideCurr[side]    = curr;
    }
}

void QWavePlotWidget::setYAxisVisible(int side, bool visible) {
    if(side == 1) { // 左侧
        left_y_visible_ = visible;
    } else if(side == 2) {
        right_y_visible_ = visible;
    }
}
// double QWavePlotWidget::timeToX(double t, double tMaxView, double plotWidth)
// {
//     if(tMaxView <= 1e-9) return m_marginLeft;
//     return m_marginLeft + (t / tMaxView) * plotWidth;
// }

double QWavePlotWidget::timeToX(double t, double tViewMin, double tViewMax, double plotWidth)
{
    double viewSpan = tViewMax - tViewMin;
    if (viewSpan <= 1e-9)
        return m_marginLeft;
    double rel = (t - tViewMin) / viewSpan;
    return m_marginLeft + rel * plotWidth;
}


double QWavePlotWidget::valueToY(double val, double yMin, double yMax, int plotHeight)
{
    if(yMax <= yMin) return m_marginTop;
    double ratio = (val - yMin) / (yMax - yMin);
    return m_marginTop + plotHeight * (1.0 - ratio);
}

QVector<double> QWavePlotWidget::genTicks(double min, double max, int tickCnt, bool y_axis)
{
    Q_UNUSED(y_axis);
    QVector<double> res;
    if(tickCnt <= 1 || max <= min)
    {
        res << min << max;
        return res;
    }
    double step = (max - min) / (tickCnt -1);
    for(int i=0;i<tickCnt;i++) {
        res << min + i*step;
    }
    return res;
}


void QWavePlotWidget::calcDataRange(double &tLatest, double &leftMin, double &leftMax, double &rightMin, double &rightMax)
{
    tLatest = 0.0;
    leftMin = 1e20; leftMax = -1e20;
    rightMin =1e20; rightMax =-1e20;
    for(auto& crv : m_curves)
    {
        if(!crv.visible) continue;
        for(auto& p : crv.points)
        {
            tLatest = std::max(tLatest, p.t);
            if(crv.useRightY)
            {
                rightMin = std::min(rightMin, p.val);
                rightMax = std::max(rightMax, p.val);
            }
            else
            {
                leftMin = std::min(leftMin, p.val);
                leftMax = std::max(leftMax, p.val);
            }
        }
    }
}

void QWavePlotWidget::paintEvent(QPaintEvent *event)
{
    Q_UNUSED(event);
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    QFont font = painter.font();
    font.setPointSize(8);
    painter.setFont(font);
    PaintCtx ctx;
    ctx.painter = &painter;
    ctx.w = width();
    ctx.h = height();
    ctx.plotW = ctx.w - m_marginLeft - m_marginRight;
    ctx.plotH = ctx.h - m_marginTop - m_marginBottom;

    double tLatest;
    double leftMin, leftMax, rightMin, rightMax;
    calcDataRange(tLatest, leftMin, leftMax, rightMin, rightMax);

    // 计算当前可视窗口：X轴模式按模式取值，时间轴模式跟随最新数据
    if (m_xMode == XAxisMode::kOpening) {
        ctx.viewMin = 0.0;
        ctx.viewMax = 100.0;          // 开度固定 0~100%
    } else if (m_xMode == XAxisMode::kDisp) {
        ctx.viewMin = 0.0;
        ctx.viewMax = 170.0;          // 实时位移固定 0~170mm（0x6301 量程）
    } else if (m_xMode == XAxisMode::kCurr) {
        calcXRefRange(ctx.viewMin, ctx.viewMax);   // 实际电流自适应
    } else {
        getViewTimeRange(tLatest, ctx.viewMin, ctx.viewMax);
    }

    updateAutoYRange(leftMin, leftMax, rightMin, rightMax);

    // 绘制外框
    painter.drawRect(m_marginLeft, m_marginTop, ctx.plotW, ctx.plotH);

    // ========= X轴（使用viewMin ~ viewMax） =========
    auto xTicks = genTicks(ctx.viewMin, ctx.viewMax, 6, false);
    drawXAxis(ctx, xTicks);

    // 左右Y轴（刻度、标签、旋转标题）
    auto leftYTicks = genTicks(m_leftYMin, m_leftYMax, 6);
    drawYAxisSide(ctx, m_leftYMin, m_leftYMax, 6, false);
    drawYAxisSide(ctx, m_rightYMin, m_rightYMax, 6, true);

    // 网格线
    drawGrid(ctx, xTicks, leftYTicks);

    // 绘制曲线（只渲染 [viewMin, viewMax] 区间内的点）
    drawCurves(ctx);
    // 换侧衔接（纯显示层）：把 1 侧曲线末端与 2 侧曲线首端之间的采样空隙连线
    drawSideBridges(ctx);

    // 阶段边界标记画在曲线之上、十字准线之下
    // drawPhaseMarkers(ctx);

    // 十字准线画在最上层，避免被曲线盖住
    drawCrosshair(ctx);
}

// ============ paintEvent 拆分出的绘制子函数 ============

void QWavePlotWidget::updateAutoYRange(double leftMin, double leftMax, double rightMin, double rightMax)
{
    if (!m_autoY)
        return;
    if (leftMin < leftMax)
    {
        m_leftYMin = leftMin;

        // 数据最大值和 floor 取大者
        double wanted = std::max(leftMax, m_leftYMaxFloor);
        if (wanted > m_leftYMaxFloor + 1e-9)
        {
            // 数据超过初始下限：抬升 floor，并通知外部同步 UI
            m_leftYMaxFloor = wanted;
            emit sigLeftYMaxChanged(wanted);
        }
        m_leftYMax = wanted;
    }
    if (rightMin < rightMax)
    {
        m_rightYMin = rightMin;

        double wanted = std::max(rightMax, m_rightYMaxFloor);
        if (wanted > m_rightYMaxFloor + 1e-9)
        {
            m_rightYMaxFloor = wanted;
            emit sigRightYMaxChanged(wanted);
        }
        m_rightYMax = wanted;
    }
}

void QWavePlotWidget::drawXAxis(PaintCtx& ctx, const QVector<double>& xTicks)
{
    QPainter& painter = *ctx.painter;
    painter.setPen(QPen(Qt::black, 1));
    const int x_axis_h = ctx.h - m_marginBottom;   // 底部X轴位置

    bool first_indx = true;
    for (double tick : xTicks)
    {
        double x = timeToX(tick, ctx.viewMin, ctx.viewMax, ctx.plotW);
        painter.drawLine(QPointF(x, x_axis_h), QPointF(x, x_axis_h + 6));
        double x_text_x = first_indx ? x - 10 : x - 25;
        if (m_axisCfg.bottom_x_unit == AxisUnit::kms) {
            painter.drawText(QRectF(x_text_x, x_axis_h + 8, 50, 20), Qt::AlignHCenter,
                             QString::number(static_cast<int>(tick * 1000)));  // ms
        } else {
            // 时间(s) 与 开度(%) 均按数值绘制
            painter.drawText(QRectF(x_text_x, x_axis_h + 8, 50, 20), Qt::AlignHCenter,
                             QString::number(tick, 'f', 1));
        }
        first_indx = false;
    }
    painter.drawText(QRect(m_marginLeft, x_axis_h + 5, ctx.plotW, 30), Qt::AlignHCenter,
                     m_axisCfg.bottom_x + GetAxisUnit(m_axisCfg.bottom_x_unit));
}

void QWavePlotWidget::drawYAxisSide(PaintCtx& ctx, double yMin, double yMax, int tickCnt, bool right)
{
    const bool visible = right ? right_y_visible_ : left_y_visible_;
    if (!visible)
        return;

    QPainter& painter = *ctx.painter;
    const double axisX = right ? (m_marginLeft + ctx.plotW) : m_marginLeft;

    auto ticks = genTicks(yMin, yMax, tickCnt);
    for (double tick : ticks)
    {
        double y = valueToY(tick, yMin, yMax, ctx.plotH);
        if (right)
            painter.drawLine(QPointF(axisX, y), QPointF(axisX + 6, y));
        else
            painter.drawLine(QPointF(axisX - 6, y), QPointF(axisX, y));
        const QString tick_text = QString::number(tick, 'f', 2);
        if (right)
            painter.drawText(QRectF(ctx.w - m_marginRight + 8, y - 10, m_marginRight - 10, 20),
                             Qt::AlignLeft|Qt::AlignVCenter, tick_text);
        else
            painter.drawText(QRectF(0, y - 10, m_marginLeft - 8, 20),
                             Qt::AlignRight|Qt::AlignVCenter, tick_text);
    }

    // 旋转的轴标题
    const QString title = right ? (m_axisCfg.right_y + GetAxisUnit(m_axisCfg.right_y_unit))
                                : (m_axisCfg.left_y + GetAxisUnit(m_axisCfg.left_y_unit));
    const QRect rect = right ? QRect(ctx.w - m_marginRight - 60, m_marginTop, m_marginRight + 90, ctx.plotH + 10)
                             : QRect(-25, m_marginTop, m_marginLeft + 90, ctx.plotH + 10);
    drawRotatedAxisLabel(painter, rect, title, right ? 90 : -90);
}

void QWavePlotWidget::drawRotatedAxisLabel(QPainter& painter, const QRect& rect, const QString& text, int angle)
{
    painter.save();
    // 1. 将坐标系原点移动到矩形中心
    painter.translate(rect.center());
    // 2. 旋转（-90 从上往下读；90 从下往上读）
    painter.rotate(angle);
    // 3. 移回原点
    painter.translate(-rect.center());
    // 在旋转后的坐标系绘制文本
    painter.drawText(rect, Qt::AlignCenter, text);
    painter.restore();
}

void QWavePlotWidget::drawGrid(PaintCtx& ctx, const QVector<double>& xTicks, const QVector<double>& leftYTicks)
{
    QPainter& painter = *ctx.painter;
    painter.setPen(QPen(QColor(210, 210, 210), 1, Qt::DotLine));
    for (double tick : xTicks)
    {
        double x = timeToX(tick, ctx.viewMin, ctx.viewMax, ctx.plotW);
        painter.drawLine(QPointF(x, m_marginTop), QPointF(x, m_marginTop + ctx.plotH));
    }
    for (double tick : leftYTicks)
    {
        double y = valueToY(tick, m_leftYMin, m_leftYMax, ctx.plotH);
        painter.drawLine(QPointF(m_marginLeft, y), QPointF(m_marginLeft + ctx.plotW, y));
    }
}

void QWavePlotWidget::drawCurves(PaintCtx& ctx)
{
    for (const auto& crv : m_curves) {
        if (!crv.visible || crv.points.size() < 2)
            continue;
        drawSingleCurve(ctx, crv);
    }
}

// 换侧衔接的最大空隙（秒）：只有 1 侧末点与 2 侧首点间隔不超过该值才连线，
// 避免把"停止后再启动"这类长时间断开误连起来。换侧空隙来自 300ms 采样轮询，
// 通常 < 0.6s。
static constexpr double kSideBridgeMaxGapSec = 1.5;

// ============ 换侧衔接（纯显示层，不修改任何数据点） ============
// 多周期循环（开环循环/往复/锯齿波）中每个周期末点都打 gap（同侧跨周期不连线），
// 这里在绘制阶段补画"换侧衔接线"：每条曲线的每个 gap 末点（该侧周期结束），
// 连接到另一侧同类型曲线中紧随其后的第一个点（该侧下一周期开始），
// 时间差 ≤ kSideBridgeMaxGapSec 才连，使图像跨周期整体视觉连续。
// 停止/长时间断开（时间差超阈值）不会误连。
void QWavePlotWidget::drawSideBridges(PaintCtx& ctx)
{
    // X轴模式（开度/位移/电流）下横坐标不是时间，1/2侧之间的时间空隙没有意义，不画衔接线
    if (m_xMode != XAxisMode::kTime)
        return;

    QPainter& painter = *ctx.painter;
    // 预先把两侧曲线按 side 分组索引，避免 O(n^2) 全表扫描
    for (const auto& crvFrom : m_curves) {
        if (!crvFrom.visible || crvFrom.points.isEmpty())
            continue;
        for (const auto& crvTo : m_curves) {
            // 只在"另一侧同类型"曲线之间衔接
            if (crvTo.side == crvFrom.side || crvTo.type != crvFrom.type ||
                !crvTo.visible || crvTo.points.isEmpty())
                continue;

            drawSideBridgeSegments(ctx, painter, crvFrom, crvTo);
        }
    }
}

// from 曲线的每个 gap 末点 → to 曲线中紧随其后的第一个点，画换侧衔接短线
void QWavePlotWidget::drawSideBridgeSegments(PaintCtx& ctx, QPainter& painter,
                                             const WaveCurve& from, const WaveCurve& to)
{
    for (const auto& p : from.points) {
        if (!p.isGap)
            continue;
        // 在 to 中找第一个 t >= p.t 的点（两点都按时间升序，线性查找即可，
        // gap 点数量 = 周期数，量级很小）
        int j = 0;
        for (; j < to.points.size(); ++j) {
            if (to.points[j].t >= p.t)
                break;
        }
        if (j >= to.points.size())
            continue;
        const WaveDataPoint& q = to.points[j];
        // 衔接线只连同一数据段内的换侧（循环周期之间）；跨段（新一轮
        // 检测）绝不衔接，否则新段开头会接着上一段结束的位置画
        if (p.session != q.session)
            continue;
        const double gap = q.t - p.t;
        if (gap <= 0.0 || gap > kSideBridgeMaxGapSec)
            continue;
        // 两端都完全在可视窗口外时不画
        if ((p.t < ctx.viewMin && q.t < ctx.viewMin) ||
            (p.t > ctx.viewMax && q.t > ctx.viewMax))
            continue;

        const double x0 = timeToX(p.t, ctx.viewMin, ctx.viewMax, ctx.plotW);
        const double x1 = timeToX(q.t, ctx.viewMin, ctx.viewMax, ctx.plotW);
        const double y0 = from.useRightY
            ? valueToY(p.val, m_rightYMin, m_rightYMax, ctx.plotH)
            : valueToY(p.val, m_leftYMin,  m_leftYMax,  ctx.plotH);
        const double y1 = to.useRightY
            ? valueToY(q.val, m_rightYMin, m_rightYMax, ctx.plotH)
            : valueToY(q.val, m_leftYMin,  m_leftYMax,  ctx.plotH);

        painter.setPen(from.pen);
        painter.drawLine(QPointF(x0, y0), QPointF(x1, y1));
    }
}

void QWavePlotWidget::drawSingleCurve(PaintCtx& ctx, const WaveCurve& crv)
{
    QPainter& painter = *ctx.painter;
    painter.setPen(crv.pen);

    auto getPixel = [&](const WaveDataPoint& dp)->QPointF{
        double x = timeToX(xValueOf(dp), ctx.viewMin, ctx.viewMax, ctx.plotW);
        double y = crv.useRightY ? valueToY(dp.val, m_rightYMin, m_rightYMax, ctx.plotH)
                                 : valueToY(dp.val, m_leftYMin, m_leftYMax, ctx.plotH);
        return QPointF(x, y);
    };

    const auto& pts = crv.points;

    if (m_xMode != XAxisMode::kTime) {
        // X轴模式（开度/实时位移/实际电流）：横坐标取各点记录的对应参考值。
        // 参考值随时间非单调，不做边界裁剪插值，只画两端都有值且都落在视野内的线段
        for (int i = 0; i < pts.size() - 1; ++i)
        {
            const WaveDataPoint& p0 = pts[i];
            const WaveDataPoint& p1 = pts[i+1];
            if (p0.isGap) continue;
            // 跨数据段（beginNewSession 前后）不连线：旧段照常显示，
            // 新段从新接收的值重新画
            if (p0.session != p1.session) continue;
            const double x0v = xValueOf(p0);
            const double x1v = xValueOf(p1);
            if (std::isnan(x0v) || std::isnan(x1v)) continue;
            if (x0v < ctx.viewMin || x0v > ctx.viewMax ||
                x1v < ctx.viewMin || x1v > ctx.viewMax)
                continue;
            painter.drawLine(getPixel(p0), getPixel(p1));
        }
        drawCurveLastValue(ctx, crv);
        return;
    }

    // 线性插值求t=clipT处的val
    auto interpVal = [](double t0, double v0, double t1, double v1, double clipT)->double{
        double alpha = (clipT - t0) / (t1 - t0);
        return v0 + alpha * (v1 - v0);
    };

    for (int i = 0; i < pts.size() - 1; ++i)
    {
        const WaveDataPoint& p0 = pts[i];
        const WaveDataPoint& p1 = pts[i+1];
        if (p0.isGap) continue;
        // 跨数据段不连线：旧段照常显示，新段从新接收的值重新画
        if (p0.session != p1.session) continue;
        const bool p0In = (p0.t >= ctx.viewMin - 1e-12) && (p0.t <= ctx.viewMax + 1e-12);
        const bool p1In = (p1.t >= ctx.viewMin - 1e-12) && (p1.t <= ctx.viewMax + 1e-12);

        QPointF sPt, ePt;
        bool doDraw = false;

        if (p0In && p1In)
        {
            // 两点都在窗口内，直接绘制
            sPt = getPixel(p0);
            ePt = getPixel(p1);
            doDraw = true;
        }
        else if (p0In && !p1In)
        {
            // p0在窗口内，p1超出右边界viewMax，求与viewMax交点
            double clipVal = interpVal(p0.t, p0.val, p1.t, p1.val, ctx.viewMax);
            sPt = getPixel(p0);
            ePt = getPixel(WaveDataPoint(ctx.viewMax, clipVal));
            doDraw = true;
        }
        else if (!p0In && p1In)
        {
            // p0在窗口左边外，p1进入窗口，求viewMin交点
            double clipVal = interpVal(p0.t, p0.val, p1.t, p1.val, ctx.viewMin);
            sPt = getPixel(WaveDataPoint(ctx.viewMin, clipVal));
            ePt = getPixel(p1);
            doDraw = true;
        }
        // 两个都在外，doDraw=false，跳过

        if (doDraw) {
            painter.drawLine(sPt, ePt);
        }
    }

    drawCurveLastValue(ctx, crv);
}

void QWavePlotWidget::drawCurveLastValue(PaintCtx& ctx, const WaveCurve& crv)
{
    QPainter& painter = *ctx.painter;
    const double dp_v = crv.points.back().val;
    const QString val_text = QString::number(dp_v, 'f', 2);
    double y;
    if (crv.useRightY) {
        y = valueToY(dp_v, m_rightYMin, m_rightYMax, ctx.plotH);
        painter.drawLine(QPointF(m_marginLeft + ctx.plotW, y), QPointF(m_marginLeft + ctx.plotW + 5, y));
        painter.drawText(QRectF(ctx.w - m_marginRight + 8, y, m_marginRight - 10, 20),
                         Qt::AlignLeft|Qt::AlignVCenter, val_text);
    } else {
        y = valueToY(dp_v, m_leftYMin, m_leftYMax, ctx.plotH);
        painter.drawLine(QPointF(m_marginLeft - 5, y), QPointF(m_marginLeft, y));
        painter.drawText(QRectF(0, y - 10, m_marginLeft - 8, 20),
                         Qt::AlignRight|Qt::AlignVCenter, val_text);
    }
}

double QWavePlotWidget::xValueOf(const WaveDataPoint& dp) const
{
    // X轴模式：横坐标用点记录的参考值（开度/实时位移/实际电流）；否则用时间
    switch (m_xMode) {
        case XAxisMode::kOpening: return dp.xref;
        case XAxisMode::kDisp:    return dp.xrefDisp;
        case XAxisMode::kCurr:    return dp.xrefCurr;
        default:                  return dp.t;
    }
}


// ============ 十字准线 ============

void QWavePlotWidget::setCrosshairEnabled(bool enable)
{
    m_crosshairEnabled = enable;
    if (!enable)
        m_cursorInPlot = false;
    update();
}

void QWavePlotWidget::mouseMoveEvent(QMouseEvent *event)
{
    m_cursorPos = event->pos();
    const QRect plotRect(m_marginLeft, m_marginTop,
                         width()  - m_marginLeft - m_marginRight,
                         height() - m_marginTop  - m_marginBottom);
    m_cursorInPlot = m_crosshairEnabled && plotRect.contains(m_cursorPos);
    if (m_crosshairEnabled)
        update();               // 数据刷新也会重绘，这里只保证鼠标移动时立即跟随
    QWidget::mouseMoveEvent(event);
}

void QWavePlotWidget::leaveEvent(QEvent *event)
{
    if (m_cursorInPlot) {
        m_cursorInPlot = false;
        update();
    }
    QWidget::leaveEvent(event);
}

double QWavePlotWidget::xToTime(double x, double tViewMin, double tViewMax, double plotWidth) const
{
    if (plotWidth <= 0)
        return tViewMin;
    const double rel = (x - m_marginLeft) / static_cast<double>(plotWidth);
    return tViewMin + rel * (tViewMax - tViewMin);
}

double QWavePlotWidget::yToValue(double y, double yMin, double yMax, int plotHeight) const
{
    if (plotHeight <= 0)
        return yMin;
    const double ratio = (m_marginTop + plotHeight - y) / static_cast<double>(plotHeight);
    return yMin + ratio * (yMax - yMin);
}

QString QWavePlotWidget::formatAxisValue(double v, bool yAxis) const
{
    if (!yAxis) {
        if (m_axisCfg.bottom_x_unit == AxisUnit::kms)
            return QString::number(static_cast<int>(v * 1000));   // ms
        return QString::number(v, 'f', 1);                        // s / 开度%
    }
    return QString::number(v, 'f', 2);
}

void QWavePlotWidget::drawCrosshair(PaintCtx& ctx)
{
    if (!m_crosshairEnabled || !m_cursorInPlot || ctx.plotW <= 0 || ctx.plotH <= 0)
        return;

    const int x0 = m_marginLeft;
    const int y0 = m_marginTop;
    const int x1 = m_marginLeft + ctx.plotW;
    const int y1 = m_marginTop  + ctx.plotH;

    const int cx = qBound(x0, m_cursorPos.x(), x1);
    const int cy = qBound(y0, m_cursorPos.y(), y1);

    QPainter& painter = *ctx.painter;
    painter.save();

    // 横竖虚线
    painter.setPen(QPen(QColor(90, 90, 90), 1, Qt::DashLine));
    painter.drawLine(QPointF(cx, y0), QPointF(cx, y1));
    painter.drawLine(QPointF(x0, cy), QPointF(x1, cy));

    // 数值标签：不透明小方框，压在刻度文字之上保证可读
    const QColor bg = palette().color(QPalette::Base);
    QFont font = painter.font();
    font.setPointSize(8);
    painter.setFont(font);

    auto drawTag = [&](const QRectF& rect, const QString& text, int align) {
        painter.setPen(QPen(QColor(120, 120, 120), 1));
        painter.fillRect(rect, bg);
        painter.drawRect(rect);
        painter.setPen(QPen(Qt::black, 1));
        painter.drawText(rect, align, text);
    };

    // X 轴：光标处的时间
    const double t = xToTime(cx, ctx.viewMin, ctx.viewMax, ctx.plotW);
    const double tagX = qBound<double>(0, cx - 28, ctx.w - 56);
    drawTag(QRectF(tagX, y1 + 8, 56, 16), formatAxisValue(t, false), Qt::AlignCenter);

    // Y 轴数值文本：按各轴量程正常格式化
    // 左 Y 轴：光标处的数值
    if (left_y_visible_) {
        const double v = yToValue(cy, m_leftYMin, m_leftYMax, ctx.plotH);
        drawTag(QRectF(1, cy - 8, m_marginLeft - 9, 16),
                formatAxisValue(v, true), Qt::AlignRight | Qt::AlignVCenter);
    }
    // 右 Y 轴：光标处的数值
    if (right_y_visible_) {
        const double v = yToValue(cy, m_rightYMin, m_rightYMax, ctx.plotH);
        drawTag(QRectF(ctx.w - m_marginRight + 8, cy - 8, m_marginRight - 10, 16),
                formatAxisValue(v, true), Qt::AlignLeft | Qt::AlignVCenter);
    }

    painter.restore();
}

void QWavePlotWidget::resetViewFollowLatest()
{
    m_viewTimeOffset = 0.0;
    m_followLatest = true;
    update();
}

void QWavePlotWidget::markGapAllCurves()
{
    for (auto& crv : m_curves)
    {
        if (!crv.points.isEmpty())
        {
            crv.points.back().isGap = true;
        }
    }
    update();
}

void QWavePlotWidget::beginNewSession()
{
    ++m_sessionId;
    // 新段的时间下界：当前所有曲线的最大末点时间。界限之前的点属于
    // 上一段的残留帧（打完断点后仍在排队的旧帧），appendData 直接丢弃，
    // 防止新段开头接着上一次结束的值画。曲线为空（刚清除过）则不设界限，
    // 否则清除后 m_time 归零的新点会被误丢
    double lastT = -1e20;
    for (const auto& crv : m_curves) {
        if (!crv.points.isEmpty())
            lastT = std::max(lastT, crv.points.back().t);
    }
    m_sessionStartT = (lastT > -1e19) ? (lastT + 1e-6) : -1e20;
    markGapAllCurves();
    update();
}

void QWavePlotWidget::markGapSide(int side)
{
    // 只给指定侧的曲线末点打 gap：该侧下一周期的首点不与前点连线，
    // 周期内数据保持连续；另一侧曲线不受影响
    for (auto& crv : m_curves)
    {
        if (crv.side == side && !crv.points.isEmpty())
        {
            crv.points.back().isGap = true;
        }
    }
    update();
}

// ============ 阶段边界标记 ============
void QWavePlotWidget::appendMarker(double time, const QString& label)
{
    WaveMarker m;
    m.t = time;
    m.label = label;
    m_markers.push_back(m);
    while (m_markers.size() > kMaxMarkers)
    {
        m_markers.removeFirst();
    }
    update();
}

void QWavePlotWidget::clearMarkers()
{
    m_markers.clear();
    update();
}

void QWavePlotWidget::drawPhaseMarkers(PaintCtx& ctx)
{
    if (m_markers.isEmpty()) return;
    QPainter& p = *ctx.painter;
    const double plotW = ctx.plotW;
    const double plotH = ctx.plotH;

    p.save();
    QPen pen(QColor(0x53, 0x4A, 0xB7));          // 紫色虚线，与曲线区分
    pen.setStyle(Qt::DashLine);
    pen.setWidthF(0.8);
    p.setPen(pen);
    QFont f = p.font();
    f.setPointSizeF(8.5);
    p.setFont(f);

    for (const auto& mk : m_markers)
    {
        if (mk.t < ctx.viewMin) continue;
        // 刚发出的标记可能比最新数据点超前不到一个轮询周期(300ms)，
        // 允许越出 viewMax 少量并钳制在控件右缘绘制，否则会出现
        // "阶段已发令、标记线迟迟不出来"的现象。
        if (mk.t > ctx.viewMax + 0.4) continue;
        double x = timeToX(mk.t, ctx.viewMin, ctx.viewMax, plotW);
        x = qBound<double>(m_marginLeft, x, ctx.w - 1.0);
        if (x < m_marginLeft - 0.5) continue;

        // 竖直虚线贯穿绘图区
        p.drawLine(QPointF(x, m_marginTop), QPointF(x, m_marginTop + plotH));

        // 顶部标签：不透明小方框，避免被曲线/网格干扰；水平方向钳制在控件内
        const QFontMetrics fm(f);
        int tw = fm.horizontalAdvance(mk.label) + 8;
        int th = fm.height() + 3;
        int bx = static_cast<int>(x) - tw / 2;
        bx = qBound(m_marginLeft, bx, ctx.w - m_marginRight - tw);
        const int by = m_marginTop + 2;

        p.setPen(Qt::NoPen);
        p.setBrush(QColor(0xEE, 0xED, 0xFE));
        p.drawRect(bx, by, tw, th);
        p.setPen(QColor(0x53, 0x4A, 0xB7));
        p.drawText(QRect(bx, by, tw, th), Qt::AlignCenter, mk.label);
    }
    p.restore();
}

void QWavePlotWidget::getViewTimeRange(double tLatest, double &viewMin, double &viewMax)
{
    if (m_followLatest)
    {
        // 自动跟随：窗口永远是最新10秒
        viewMax = tLatest;
        viewMin = tLatest - m_timeWindow;
    }
    else
    {
        // 手动滚动偏移：窗口整体左移 m_viewTimeOffset 秒
        viewMax = tLatest - m_viewTimeOffset;
        viewMin = viewMax - m_timeWindow;
    }
    // 边界保护：最小时间不能小于0
    if (viewMin < 0.0)
    {
        viewMin = 0.0;
        viewMax = viewMin + m_timeWindow;
    }
}

void QWavePlotWidget::calcXRefRange(double& xMin, double& xMax)
{
    // 遍历所有可见曲线点的 xrefCurr 求最小/最大值（NaN 点跳过）
    double lo = std::numeric_limits<double>::max();
    double hi = std::numeric_limits<double>::lowest();
    for (const auto& c : m_curves) {
        if (!c.visible) continue;
        for (const auto& p : c.points) {
            if (std::isnan(p.xrefCurr)) continue;
            if (p.xrefCurr < lo) lo = p.xrefCurr;
            if (p.xrefCurr > hi) hi = p.xrefCurr;
        }
    }
    if (lo > hi) {
        // 无有效数据：给默认量程
        xMin = 0.0;
        xMax = 1000.0;
        return;
    }
    // 5% 边距 + 最小跨度保护，避免数据未铺开时刻度过密
    const double pad = std::max((hi - lo) * 0.05, 5.0);
    xMin = std::max(0.0, lo - pad);
    xMax = hi + pad;
}

void QWavePlotWidget::wheelEvent(QWheelEvent *event)
{
    // X轴模式（开度/位移/电流）：横坐标不是时间，无滚动浏览概念
    if (m_xMode != XAxisMode::kTime)
    {
        QWidget::wheelEvent(event);
        return;
    }

    int delta = event->angleDelta().y();
    if (delta == 0)
    {
        QWidget::wheelEvent(event);
        return;
    }

    // 先拿到当前最新时间，用于计算可滚动的上限
    double tLatest, lMin, lMax, rMin, rMax;
    calcDataRange(tLatest, lMin, lMax, rMin, rMax);

    // 允许的最大偏移：使得 viewMin = tLatest - offset - window >= 0
    double maxOffset = std::max(0.0, tLatest - m_timeWindow);

    m_followLatest = false;

    if (delta > 0)
    {
        m_viewTimeOffset += m_scrollStepSec;
        // 关键：到达最左侧后不再继续累加
        if (m_viewTimeOffset > maxOffset)
        {
            m_viewTimeOffset = maxOffset;
        }
    }
    else
    {
        m_viewTimeOffset -= m_scrollStepSec;
        if (m_viewTimeOffset <= 0.0)
        {
            m_viewTimeOffset = 0.0;
            m_followLatest = true;
        }
    }

    update();
    event->accept();
}

void QWavePlotWidget::setLeftYMaxFloor(double v)
{
    m_leftYMaxFloor = v;
    update();
}

void QWavePlotWidget::setRightYMaxFloor(double v)
{
    m_rightYMaxFloor = v;
    update();
}