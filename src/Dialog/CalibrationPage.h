#ifndef _CALIBRATION_PAGE_H_
#define _CALIBRATION_PAGE_H_

#include "QtWidgets.h"
#include <map>
#include "QWavePlot.h"
#include <thread>
#include <atomic>
#include <iostream>
#include <QDateTime>
#include "BasicInfoBar.h"
#include "CanDriver.h"
#include <QTimer>

enum ControlAction {kActNone, kControlSide1, kControlSide2, kControlCurr1, kControlCurr2, kOpenCycle, kCloseStep, kCloseRamp, kMotionActive, kCalib, kConfirmCalib, kSawtooth};
enum CalibState {kEnd, kStart, kConfirm};

enum LoopMode { kOpenLoop, kClosedLoop };

enum LoopSide { kSideNone, kSideOne, kSideTwo};
static constexpr int kResendIntervalMs = 500;
struct ControlContext {
    LoopSide side = kSideNone;
    int value = 0;                             // 已解析好的目标值
    std::array<uint8_t, 8> target_cmd{};       // SDO_PWM_OPEN_1 / SDO_CUR_OPEN_1 / SDO_SEND_TARGET_1 ...
    std::vector<uint8_t> close_cmd;
    int factor = 1;                            // 10=开环位移，1=电流/闭环
    LoopMode loop_mode = kOpenLoop;            // kOpenLoop / kClosedLoop
    bool need_set_pid = false;                 // 闭环时下发 PID
    std::vector<uint8_t> rpdo2_cfg_cmd;        // 非空：启动时先下发一帧RPDO2配置（斜坡类型）
    bool need_ramp_close = false;              // 取消时按0%目标缓降，位移到位后才停止发送（闭环斜坡）
};

struct DrawCurveInfo {
    int side; // 1 | 2 侧
    double time = 0.0; // 时间
    double pos_mm = 0.0; // 实际位移
    double deviation = 0.0; // 控制偏差
    double demand_value = 0.0; // 最终需求值

    double pwm_ratio = 0.0; // PWM输出值占空比
    double real_curr = 0.0; // 实际电流
    double target_curr = 0.0; // 目标电流
    double opening = 0.0; // 开度(%)：1侧为正，2侧为负
};

struct Tpdo2PositionInfo {
    bool valid{false};              // 是否解析成功
    int valveId{0};                // 1=阀1，2=阀2
    uint8_t runMode{0};            // B0高4位，0x6042运行模式
    uint8_t windowMonitorStatus{0};// B1 0x6374窗口监控状态
    int16_t rawPosition{0};        // 0x6301阀芯原始位置反馈 0~1000
    int16_t ctrlDeviation{0};      // 0x6350闭环控制偏差
    int16_t demandValue{0};       // 0x6310最终需求值
    double posMm{0.0};             // 换算后物理位移 mm
    double deviationMm{0.0};             // 闭环控制偏差 mm
    double demandValueMm{0.0};             // 最终需求值 mm
    // B1状态位拆解
    bool bit0_ReachDelay{false};   // Bit0:到位且满足延时
    bool bit1_InWindow{false};     // Bit1:瞬时位置到达窗口内
    bool bit2_MonitorEnable{false};// Bit2:监控已开启
    bool bit3_WindowErr{false};    // Bit3:窗口监控异常
};

struct Tpdo3CurrentInfo {
    bool valid{false};               // 解析是否有效
    int16_t pwmOutput{0};           // B0‑1 0x2014 PWM输出，范围±10000
    int16_t actualCurrentMa{0};     // B2‑3 0x2011 实际电流 mA，±12600
    int16_t targetCurrentMa{0};     // B4‑5 0x2012 目标电流 mA，±12600
    uint16_t reserved{0};           // B6‑7 保留字段

    // 从PWM输出符号判断是哪个阀：1阀1，2阀2
    int GetValveId() const {
        if(pwmOutput >= 0)
            return 1;
        else
            return 2;
    }
    double GetPwmAbs() const {
        return static_cast<double>(std::abs(static_cast<int>(pwmOutput)));
    }
    double GetActualCurrentAbsMa() const {
        return static_cast<double>(std::abs(static_cast<int>(actualCurrentMa)));
    }
    double GetTargetCurrentAbsMa() const {
        return static_cast<double>(std::abs(static_cast<int>(targetCurrentMa)));
    }
};

Q_DECLARE_METATYPE(DrawCurveInfo)
struct BasicInfo;
struct can_frame;
class BasicInfoBar;
class QWavePlotWithLegendWidget;
class CalibrationPage : public QWidget {
    Q_OBJECT    

public:
    CalibrationPage(QWidget* parent = nullptr);
    ~CalibrationPage(){}
    void InitBasicInfo(BasicInfo info);
    void SetChannelCount(const QString& channel_count);
    double GetRampRadio();
    bool WaitCommandsDrained(int timeout_ms = 3000);
    // 程序退出前的兜底停止（幂等）：趁 QApplication/事件循环还在时，
    // 停掉循环线程、绘图线程、stay/斜坡定时器。否则 main() 返回后进入
    // 静态销毁阶段，这些线程仍在运行、Qt 对象在"无事件分发器"状态下被
    // 析构/启动定时器，控制台报 QBasicTimer::start 相关告警
    void ForceStopForExit();

protected:
    void resizeEvent(QResizeEvent* event) override;

private:
    void InitPage();
    void InitPageTimer();
    void OpenTimer(LoopSide side);
    void CloseTimer(LoopSide side);
    // 切换控制侧/开始新检测前使 TPDO 缓存失效：tpdo_2_info_/tpdo_3_info_
    // 里残留的是上一个阀的数据（解析函数只收当前侧），若不清，新一轮
    // 检测开头的几帧会把上一阀的结束位置画到当前阀的曲线上
    void InvalidateTpdoInfo();

    QWidget* CreateControlArea();
    QWidget* CreatePIDSettingArea();
    QWidget* CreateDisplacementArea();
    void InitCalibState(int row);
    void InitCalibValues(int row);
    void SetRowCalib(int row, bool calib);
    void UpdateCalibInfo();
    QWidget* CreateSignalResponseArea();

    QWidget* CreateWaveformArea();

    bool IsOnSideControl1();

    void ChangeLoopMode(LoopMode mode);

    void HandleControlEvent(bool checked, const ControlContext& ctx);

    void StartDrawThread();
    void StopDrawThread();
    void DrawStay(const DrawCurveInfo &info);
    // 开度计算：根据0x6301原始位移，在标定表的开度-位移映射点间线性插值
    // 开度 = 区间下限开度 + (当前位移-下限位移)/(上限位移-下限位移) * 区间开度跨度
    double ComputeOpening(int side, double raw_pos) const;

    bool StartLoopCycle();
    void StopLoopCycle();
    void ExecuteLoopCycle();
    // 锯齿波单侧完整时序：上升(斜坡到目标+工作位停留) → 下降(斜坡回0+中位停留)
    bool RunSawtoothSide(LoopSide side, int percent, int ramp_ms,
                         int work_stay, int neutral_stay);
    // 发送一帧开环指令：更新对应侧的 cur_fa_val_X_cmd_ 并推入 CAN
    // 返回 true 表示本帧已确认写入总线（直发模式）或已入队（队列模式）
    bool PushOpenLoopCmd(LoopSide side,
                         const std::array<uint8_t, 8>& target_cmd,
                         int percent, int factor);
    // 边等待、边重发：total_ms 内按 resend_interval_ms_ 周期重发；
    // 返回 false 表示被中断（stop_requested_ 或 is_open_running_ 变化）
    bool WaitAndResend(int total_ms, LoopSide side,
                       const std::array<uint8_t, 8>& target_cmd,
                       int percent, int factor);

    // 单侧完整时序：中位 → 工作位 → 中位；返回 false 表示被中断
    bool RunOpenLoopSide(LoopSide side, int percent,
                         const std::array<uint8_t, 8>& target_cmd,
                         int neutral_ms, int work_ms, int factor);
    // PID
    void SetPIDParam();
    // 按指定侧下发PID参数（标定/验证按表格行分侧，不走侧切换按钮）
    void SetPIDParamForSide(bool side_one);
    // 闭环斜坡响应的控制上下文（1/2侧共用）
    ControlContext MakeRampContext();
    // 停止闭环斜坡：ramp_close=true 缓降回0%后再停止；false 立即停止（切换到阶跃时用）
    void StopRampResponse(bool ramp_close);
    // 取消斜坡后的缓降流程：周期下发0%目标，位移到达标定0%开度后停止
    void StartRampClose(LoopSide side, const std::vector<uint8_t>& zero_cmd);
    void FinishRampClose();
    // 缓降期间禁止其他操作
    void SetRampClosingUI(bool closing);
    bool IsRampClosing() const { return ramp_closing_.load(); }

   int GetRampTime() const;
   void StopCalib();
   void SetTargetOpening();

signals:
    void SendDrawStayFaInfo(const DrawCurveInfo &info);
    void SendOpenLoopFinished();
    void SendInfoChanged(InfoType type, QString value);
    void SendRowValue(QString value, QString idx, QString sub_idx);
    void SendCalibCurrentValue(double value);
    void SendStopReadNMTCmd();
     void SendMarkGapAllCurves();
    // 只给指定侧(1/2)的曲线末点打 gap：跨周期断开、周期内连续
    void SendMarkGapSideCurves(int side);
    // 阶段边界标记：往复/循环每个阶段（中位/工作位）开始时发出，
    // 波形图上画竖直虚线并标注阶段名，方便在图上直接读各阶段时长。
    // plot_t 在 worker 线程 emit 前取好（绘图时间轴当前值），
    // 避免排队到主线程后才取时间——主线程忙时标记会整体右移零点几秒。
    void SendPhaseMark(QString label, double plot_t);

public slots:
    void SetRampRadio(int radio);
    void OnCloseControl();

private slots:
    void OnControl1BtnClicked(bool checked);
    void OnControl2BtnClicked(bool checked);
    void OnControlCur1BtnClicked(bool checked);
    void OnControlCur2BtnClicked(bool checked);
    void OnCycleBtnClicked(bool checked);

    void OnPIDSideBtnClicked();
    void OnPIDStepBtnClicked(bool checked);
    void OnPIDRampBtnClicked(bool checked);
    void OnPIDMotionBtnClicked(bool checked);
    void OnPIDSaveBtnClicked();

    void OnCalibButtonClicked(int row, int column);
    void OnSaveCalibValueBtnCLicked();

    void OnSineWaveBtnClicked();
    void OnSawtoothWaveBtnClicked(bool checked);
    // 锯齿波周期执行（在 open_loop_thread_ 线程中运行）
    void ExecuteSawtoothCycle();

    // 位移曲线绘制
    void OnTimePushCmd();
    void OnReadTpdo2Position(can_frame frame);
    void OnReadTpdo3Current(can_frame frame);
    // 斜坡缓降到位检测
    void OnRampCloseCheck();

    void OnDrawStayFa();

private:
    QTimer *stay_timer_1_ = nullptr;
    QTimer *stay_timer_2_ = nullptr;
    mutable std::mutex tpdo_mtx_;
    Tpdo2PositionInfo tpdo_2_info_{};
    Tpdo3CurrentInfo tpdo_3_info_{};

    std::atomic<bool> draw_curve_running_{false};
    QThread *draw_curve_thread_ = nullptr;

    // 闭环斜坡取消后的缓降状态
    QTimer* ramp_close_timer_ = nullptr;
    std::atomic<bool> ramp_closing_{false};
    LoopSide ramp_close_side_ = kSideNone;
    qint64 ramp_close_start_ms_ = 0;
    bool ramp_response_running_ = false;   // 斜坡响应是否在运行（区分"取消"与"未启动时误点"）
    std::mutex cmd_mtx_;
    std::vector<uint8_t> cur_fa_val_1_cmd_; //当前开阀1 cmd
    std::vector<uint8_t> cur_fa_val_2_cmd_;    

    QHBoxLayout* main_layout_ = nullptr;
    BasicInfoBar* basic_info_bar_ = nullptr;
    QGroupBox* control_group_ = nullptr;
    QLineEdit* output_cycle_1_edit_ = nullptr;
    QLineEdit* output_cycle_2_edit_ = nullptr;
    QLineEdit* cycle_count_edit_ = nullptr;
    QLineEdit* neutral_time_edit_ = nullptr;
    QLineEdit* work_time_edit_ = nullptr;

    LoopMode cur_loop_mode_ = kOpenLoop; // 当前模式： 开环 | 闭环

    std::atomic<bool> is_open_running_{false};
    QThread *open_loop_thread_ = nullptr;
    bool is_on_cycle_ = false;
    // LoopSide curr_side_ = kSideNone;
    std::atomic<int> curr_side_{kSideNone};

    QPushButton* control_1_btn_ = nullptr;
    QPushButton* control_2_btn_ = nullptr;
    QPushButton* control_cur_1_btn_ = nullptr;
    QPushButton* control_cur_2_btn_ = nullptr;
    QPushButton* cycle_btn_ = nullptr;

    QGroupBox* pid_group_ = nullptr;
    QLineEdit* p_edit_ = nullptr;
    QLineEdit* i_edit_ = nullptr;
    QLineEdit* d_edit_ = nullptr;
    QLineEdit* target_edit_ = nullptr;
    QLineEdit* ramp_edit_ = nullptr;
    QGroupBox* displacement_group_ = nullptr;
    QGroupBox* signal_group_ = nullptr;
    QGroupBox* waveform_group_ = nullptr;
    // QComboBox* side_combo_ = nullptr;
    bool on_side_1_ = true;
    QPushButton *side_btn_ = nullptr;
    QPushButton *step_btn_ = nullptr;
    QPushButton *ramp_btn_ = nullptr;
    QPushButton *motion_btn_ = nullptr;
    QPushButton *save_pid_btn_ = nullptr;
    QPushButton *sawtooth_wave_btn_ = nullptr;   // 周期信号区锯齿波

    QLineEdit* target_flow_edit_ = nullptr;

    double ramp_radio_1_ = 250.0;
    double ramp_radio_2_ = 250.0;

    QTableWidget* displace_table_ = nullptr;
    QRangeSlider* range_slider_ = nullptr;
    QLabel* info_label_ = nullptr;
    int select_calib_ = 0;

    std::map<QPushButton*, CalibState> states_map_;
    std::vector<QPushButton*> calib_btns_;
    std::vector<QPushButton*> verify_btns_;
    CalibState calib_state_ = kEnd; //标定按钮
    bool already_on_calib_ = false;

    QLineEdit *displace_target_edit_ = nullptr;
    QLineEdit *actual_value_edit_ = nullptr;
    bool on_calibrat_ = false;

    //周期信号响应区
    QLineEdit* cycle_signal_count_edit_ = nullptr;
    QLineEdit* signal_target_value_edit_ = nullptr;
    QLineEdit* up_time_edit_ = nullptr;
    QLineEdit* down_time_edit_ = nullptr;
    QLineEdit* stop_time_edit_ = nullptr;
    QComboBox* mode_select_combo_ = nullptr;   // 1侧/2侧/双侧曲线运动

    QWavePlotWithLegendWidget* m_wavePlot = nullptr;
    // 左侧
    std::condition_variable cv_;
    std::mutex cv_mtx_;
    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> is_stopping_{false};
    std::mutex m_time_mtx_;
    double m_time = 0.0;
    QDateTime m_time_;
    // 清除按钮按下后置 true，等绘图线程真正开始计时（OnDrawStayFa 首帧）时才重置，
    // 避免清除到下次启动绘图之间的空闲间隔被计入 m_time
    bool m_time_need_reset_ = false;
    // 读取绘图时间轴当前值（与 OnDrawStayFa 的 m_time 同源、同锁）
    double CurrentPlotTime();
    // WavePlotTool* m_waveTool{nullptr};
    // QCPGraph* m_graphSine{nullptr};    // 正弦波 绑定左Y（流量）
    // QCPGraph* m_graphSaw{nullptr};     // 锯齿波 绑定右Y（位移）

   QMap<int, int> calib_row_value_;
   int ramp_check_min_ = 10000000;
   // 闭环斜坡缓降停止判定：到达0%后需确认位移不再变化才停止，
   // 避免最后一包数据未到就提前结束
   bool ramp_close_reached_ = false;       // 是否已进入0%误差范围
   int  ramp_close_stable_cnt_ = 0;        // 连续"位移不变"次数
   double ramp_close_last_pos_ = -1.0;     // 上次轮询的位移值(<0=无效)

   ControlAction control_mode_ = ControlAction::kActNone;
};



#endif // _CALIBRATION_PAGE_H_