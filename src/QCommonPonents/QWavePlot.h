#ifndef QWAVEPLOTWIDGET_H
#define QWAVEPLOTWIDGET_H
#include <QWidget>
#include <QPainter>
#include <QVector>
#include <QPen>
#include <functional>
#include <limits>
struct WaveDataPoint
{
    double t = 0.0;
    double val = 0.0;
    bool   isGap = false;
    // 数据段号：beginNewSession() 之后的点属于新段，跨段点之间不连线。
    // 旧段数据保留可查看，新段从新接收的值重新记录（分段数组效果）
    long long session = 0;
    // 该采样时刻所属阀侧的开度(0~100%)：X轴=开度模式的横坐标；NaN=未记录
    double xref = std::numeric_limits<double>::quiet_NaN();
    // 该采样时刻所属阀侧的实时位移(mm)/实际电流(mA)：X轴=实时位移/实际电流模式的横坐标
    double xrefDisp = std::numeric_limits<double>::quiet_NaN();
    double xrefCurr = std::numeric_limits<double>::quiet_NaN();

    WaveDataPoint() = default;
    WaveDataPoint(double t_, double v_) : t(t_), val(v_) {}
};
// X 轴模式：时间 / 开度 / 实时位移 / 实际电流
enum class XAxisMode {kTime, kOpening, kDisp, kCurr};
// {"阀芯实时位移", "位移闭环控制偏差", "最终需求值", "PWM 输出占空比", "电磁铁实际电流", "电磁铁目标电流"};
enum class WaveCurveType {kRealDisp = 0, kCloseLoopErr, kDemandVal, kPWMRatio, kRealCurrent, kTargetCurrent, kOpening};
struct WaveCurve
{
    QString name;
    int side;
    QPen pen;
    bool useRightY;
    bool visible;
    WaveCurveType type;
    QVector<WaveDataPoint> points;
};

enum class AxisName {kLeftY, kRightY, kBottomX};
// 阶段边界标记：在时间轴上画一条竖直虚线并标注阶段名（如"1侧 中位"），
// 用于在图上直接读出每个阶段的起止与时长
struct WaveMarker
{
    double t = 0.0;
    QString label;
};
enum class AxisUnit {knone, kms, ks, kmm, kmA, kp};
// 阀芯实时位移", "位移闭环控制偏差", "最终需求值", "PWM输出占空比
struct AxisConfig
{
    QString left_y;
    QString right_y;
    QString bottom_x;

    AxisUnit left_y_unit;
    AxisUnit right_y_unit;
    AxisUnit bottom_x_unit;
};

class QWavePlotWidget : public QWidget
{
    Q_OBJECT
public:

    explicit QWavePlotWidget(QWidget *parent = nullptr);
    QVector<WaveDataPoint> getCurvePoints(int idx) const;
    void setupAxis(const AxisConfig& cfg);
    void updateAxis(AxisName name, QString label, AxisUnit unit);
    int addCurve(const QString& name, const QPen& pen, bool useRightY, WaveCurveType type, bool visible);
    int addCurve(WaveCurve curve);
    void appendData(int curveIndex, double time, double value);
    void appendData(int side, WaveCurveType type, double time, double value);
    // 按曲线类型追加（用于全局唯一的曲线，如合并后的单条"开度"曲线）
    void appendDataByType(WaveCurveType type, double time, double value);
    void setMaxPointCount(int cnt);
    void setTimeWindow(double sec);
    void clearAll();
    void setLeftYRange(double min, double max);
    void setRightYRange(double min, double max);
    void setAutoY(bool enable);
    // 可见性接口，供外部QCheckBox调用
    void setCurveVisible(int curveIndex, bool visible);
    bool isCurveVisible(int curveIndex) const;
    void setAllCurveVisible(bool visible);
    void showCurveType(bool use_right, WaveCurveType type);
    int curveCount() const { return m_curves.size(); }
    QString curveName(int idx) const;
    QPen curvePen(int idx) const;
    // 新增：重置视图到跟随最新
    void resetViewFollowLatest();
    void markGapAllCurves();
    // 只给指定侧(1/2)的曲线末点打 gap：跨周期断开、周期内连续（多周期循环用）
    void markGapSide(int side);
    // 开启新数据段：段号+1。之后追加的点属于新段，与旧段的点互不连线；
    // 旧段数据保留照常显示。同时以当前最大末点时间为界，丢弃界限之前的
    // 残留帧（打完断点后仍在排队的旧帧），防止新段开头接着旧值画
    void beginNewSession();
    // 阶段边界标记：在时间 time 处画竖直虚线并标注 label
    void appendMarker(double time, const QString& label);
    void clearMarkers();
    void setLeftYMaxFloor(double v);
    void setRightYMaxFloor(double v);
    double leftYMaxFloor()  const { return m_leftYMaxFloor; }
    double rightYMaxFloor() const { return m_rightYMaxFloor; }

    void setYAxisVisible(int side, bool visible);

    // ============ X轴模式（时间/开度/实时位移/实际电流） ============
    // X轴横坐标改为开度(0~100%)；false恢复时间轴（保留接口兼容，UI已隐藏"开度"选项）
    void setXAxisOpening(bool enable);
    // 通用X轴模式切换：时间/开度/实时位移/实际电流
    void setXAxisMode(XAxisMode mode);
    // 记录某侧(1/2)最新一帧的开度/实时位移/实际电流；之后 appendData 该侧曲线的
    // 点会带上这三个参考值(xref/xrefDisp/xrefCurr)，供对应X轴模式作横坐标。
    // 调用方每帧先 setSideRefValues 再追加数据
    void setSideRefValues(int side, double opening, double disp, double curr);

    // 十字准线：鼠标在绘图区内时画横竖虚线，并在对应坐标轴处显示当前数值
    void setCrosshairEnabled(bool enable);
    bool crosshairEnabled() const { return m_crosshairEnabled; }
signals:
    // 当某条曲线第一次写入数据时触发
    void sigCurveFirstData(int curveIdx);
    void sigLeftYMaxChanged(double newMax);
    void sigRightYMaxChanged(double newMax);

protected:
    void paintEvent(QPaintEvent *event) override;
    // 重写鼠标滚轮事件
    void wheelEvent(QWheelEvent *event) override;
    // 鼠标移动/离开：驱动十字准线
    void mouseMoveEvent(QMouseEvent *event) override;
    void leaveEvent(QEvent *event) override;
private:
    AxisConfig m_axisCfg;
    QVector<WaveCurve> m_curves;
    // 各曲线创建时的默认可见状态，clearAll 时用它恢复 visible（与图例 checkbox 同步）
    // 当前左右轴选中的曲线类型（showCurveType 记录）。清除(clearAll)恢复
    // 可见性时按这里记录的类型，而不是编译期默认值——否则切换轴类型后
    // 按清除，曲线会退回默认的 PWM/实时位移，与下拉框选择脱节
    WaveCurveType m_leftSelType  = WaveCurveType::kPWMRatio;
    WaveCurveType m_rightSelType = WaveCurveType::kRealDisp;
    // 阶段边界标记（appendMarker 写入，drawPhaseMarkers 绘制）
    QVector<WaveMarker> m_markers;
    static constexpr int kMaxMarkers = 200;
    int m_maxPoints = 3000;
    double m_timeWindow = 10.0;
    bool m_autoY = true;
    double m_leftYMin{-1.0}, m_leftYMax{1.0};
    double m_rightYMin{-1.0}, m_rightYMax{1.0};
    const int m_marginLeft = 70;
    const int m_marginRight = 70;
    const int m_marginTop = 30;
    const int m_marginBottom = 45;
    double m_leftYMaxFloor  = 0.0;
    double m_rightYMaxFloor = 0.0;
    bool left_y_visible_ = true;
    bool right_y_visible_ = true;
    // X轴模式：kTime=时间(默认)；kOpening=开度(视野0~100)；
    // kDisp=实时位移(视野0~170mm)；kCurr=实际电流(视野自适应)
    XAxisMode m_xMode = XAxisMode::kTime;
    // ============ 数据分段 ============
    // 当前段号（beginNewSession 递增），appendData 给新点盖当前段号
    long long m_sessionId = 0;
    // 新段的时间下界：早于该时间的点属于上一段的残留帧，appendData 直接丢弃；
    // -1e20 表示无界限（曲线为空，如刚清除过）
    double m_sessionStartT = -1e20;
    // 各侧(下标1/2)最近一次记录的开度/实时位移/实际电流；NaN=未记录
    double m_sideOpening[3] = {std::numeric_limits<double>::quiet_NaN(),
                               std::numeric_limits<double>::quiet_NaN(),
                               std::numeric_limits<double>::quiet_NaN()};
    double m_sideDisp[3] = {std::numeric_limits<double>::quiet_NaN(),
                            std::numeric_limits<double>::quiet_NaN(),
                            std::numeric_limits<double>::quiet_NaN()};
    double m_sideCurr[3] = {std::numeric_limits<double>::quiet_NaN(),
                            std::numeric_limits<double>::quiet_NaN(),
                            std::numeric_limits<double>::quiet_NaN()};
    // ============ 新增滚动交互变量 ============
    // 时间偏移：可视窗口整体向左偏移多少秒
    double m_viewTimeOffset = 0.0;
    // 是否自动跟随最新数据（未手动滚动时为true）
    bool m_followLatest = true;
    // 滚轮每次滚动偏移步长(秒)
    const double m_scrollStepSec = 1.0;
    // ==========================================

    double timeToX(double t, double tViewMin, double tViewMax, double plotWidth);
    double valueToY(double val, double yMin, double yMax, int plotHeight);
    void calcDataRange(double& tLatest,
                       double& leftMin, double& leftMax,
                       double& rightMin, double& rightMax);
    QVector<double> genTicks(double min, double max, int tickCnt, bool y_axis = true);
    // 计算当前可视窗口 [viewMin, viewMax]
    void getViewTimeRange(double tLatest, double& viewMin, double& viewMax);
    // X轴=实际电流模式：遍历各曲线点的 xrefCurr 求自适应视野（带5%边距）
    void calcXRefRange(double& xMin, double& xMax);

    // ============ paintEvent 拆分出的绘制子函数 ============
    // 画布上下文：绘制子函数共享的几何/窗口参数
    struct PaintCtx {
        QPainter* painter = nullptr;
        int w = 0, h = 0;          // 控件尺寸
        int plotW = 0, plotH = 0;  // 绘图区尺寸
        double viewMin = 0.0;      // 可视时间窗口
        double viewMax = 0.0;
    };
    // 自动量程计算（m_autoY 时更新左右 Y 范围，必要时抬升 floor 并发信号）
    void updateAutoYRange(double leftMin, double leftMax, double rightMin, double rightMax);
    // X轴：底部刻度、标签、轴标题（X=开度模式横坐标为开度0~100）
    void drawXAxis(PaintCtx& ctx, const QVector<double>& xTicks);
    // Y轴一侧：刻度、标签、旋转的轴标题；right=false 左轴 / true 右轴
    void drawYAxisSide(PaintCtx& ctx, double yMin, double yMax, int tickCnt, bool right);
    // 旋转绘制的轴标题
    void drawRotatedAxisLabel(QPainter& painter, const QRect& rect, const QString& text, int angle);
    // 网格线
    void drawGrid(PaintCtx& ctx, const QVector<double>& xTicks, const QVector<double>& leftYTicks);
    // 曲线绘制
    void drawCurves(PaintCtx& ctx);
    void drawSingleCurve(PaintCtx& ctx, const WaveCurve& crv);
    // 换侧衔接（纯显示层）：每条曲线的 gap 末点（周期结束）连另一侧紧随其后的
    // 首点（下周期开始），时间差 ≤ 阈值才连；同侧跨周期不连线
    void drawSideBridges(PaintCtx& ctx);
    // from 曲线的每个 gap 末点 → to 曲线中紧随其后的第一个点，画衔接短线
    void drawSideBridgeSegments(PaintCtx& ctx, QPainter& painter,
                                const WaveCurve& from, const WaveCurve& to);
    // 阶段边界标记：竖直虚线 + 顶部标签
    void drawPhaseMarkers(PaintCtx& ctx);
    // 曲线末端实时数值标注
    void drawCurveLastValue(PaintCtx& ctx, const WaveCurve& crv);
    // 数据点的横坐标值：X轴模式用点记录的参考值(开度/位移/电流)，否则用时间t
    double xValueOf(const WaveDataPoint& dp) const;

    // ============ 十字准线 ============
    bool m_crosshairEnabled = true;   // 总开关
    bool m_cursorInPlot     = false;  // 鼠标是否在绘图区内
    QPoint m_cursorPos;               // 最近一次鼠标位置
    // 像素坐标 -> 数据值（timeToX / valueToY 的逆变换）
    double xToTime(double x, double tViewMin, double tViewMax, double plotWidth) const;
    double yToValue(double y, double yMin, double yMax, int plotHeight) const;
    // 轴数值格式化：yAxis=false 走 X 轴（时间），true 走 Y 轴
    QString formatAxisValue(double v, bool yAxis) const;
    void drawCrosshair(PaintCtx& ctx);
};
#endif // QWAVEPLOTWIDGET_H
