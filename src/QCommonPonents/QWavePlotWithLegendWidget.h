#ifndef QWAVEPLOTWITHLEGENDWIDGET_H
#define QWAVEPLOTWITHLEGENDWIDGET_H

#include <QWidget>
#include <QVBoxLayout>
#include <QCheckBox>
#include <QLabel>
#include <QPen>
#include <QLineEdit>
#include "QWavePlot.h"
#include "FlowLayout.h"

// 单条图例组合容器：CheckBox + 颜色线条 + 文本
struct LegendItem
{
    QWidget* groupWidget = nullptr; // 整组的容器
    QCheckBox* checkBox = nullptr;
    QLabel* lineLabel = nullptr; // 绘制彩色线段
    int curveIndex = -1;
};

class QWavePlotWithLegendWidget : public QWidget
{
    Q_OBJECT
public:
    explicit QWavePlotWithLegendWidget(QWidget *parent = nullptr);

    // 完全透传绘图控件所有接口
    void setupAxis(const AxisConfig& cfg);
    void updateAxis(AxisName name, QString label, AxisUnit unit);
    int addCurve(const QString& name, const QPen& pen, bool useRightY, WaveCurveType type, bool visible);
    int addCurve(WaveCurve curve);
    void appendData(int curveIndex, double time, double value);
    void appendData(int side, WaveCurveType type, double time, double value);
    void appendDataByType(WaveCurveType type, double time, double value);
    void setMaxPointCount(int cnt);
    void setTimeWindow(double sec);
    void clearAll();
    void setLeftYRange(double min, double max);
    void setRightYRange(double min, double max);
    void setAutoY(bool enable);
    void setCurveVisible(int curveIndex, bool visible);
    bool isCurveVisible(int curveIndex) const;
    void setAllCurveVisible(bool visible);
    void showCurveType(bool use_right, WaveCurveType type);
    void tryRefreshLegend();
    void markGapAllCurves();
    // 只给指定侧(1/2)的曲线末点打 gap（跨周期断开、周期内连续）
    void markGapSide(int side);
    // 开启新数据段：旧数据保留显示，新接收的值重新记录、跨段互不连线
    void beginNewSession();
    // 阶段边界标记透传：时间轴上画竖直虚线并标注阶段名
    void appendMarker(double time, const QString& label);
    void clearMarkers();
    void setLeftYMaxFloor(double maxClamp);
    void setRightYMaxFloor(double maxClamp);

    void setYAxisVisible(int side, bool visible);
    // X轴=开度模式透传：横坐标改为各点开度(0~100)；记录各侧最新开度供数据点携带
    void setXAxisOpening(bool enable);
    // 通用X轴模式透传：时间/开度/实时位移/实际电流
    void setXAxisMode(XAxisMode mode);
    // 记录某侧最新一帧的开度/实时位移/实际电流透传
    void setSideRefValues(int side, double opening, double disp, double curr);
private:
    // 刷新图例：只保留有数据的曲线图例，无数据则销毁
    void refreshLegend();
    // 销毁全部图例组件
    void clearAllLegendItems();
    // 创建单条图例组合
    LegendItem createLegendItem(int curveIdx);

private:
    QVBoxLayout* m_mainLayout;
    QWavePlotWidget* m_plot;
    QLineEdit *m_left_max_y;
    QLineEdit *m_right_max_y;
    QWidget* m_legendContainer;
    FlowLayout* m_legendFlowLayout;
    QList<LegendItem> m_legendItems;

};

#endif // QWAVEPLOTWITHLEGENDWIDGET_H
