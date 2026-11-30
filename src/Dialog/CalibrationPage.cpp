#include "CalibrationPage.h"


#include "TaskMgr.h"
#include "can_cmd.h"
#include "Utils.h"
#include "MgrUtil.h"
#include "QWavePlotWithLegendWidget.h"
#include "CustomDelegate.h"
#include <QDebug>
#include <iostream>
#include <QThread>
#include <QCoreApplication>
#include <QEventLoop>
#include <mutex>
#include <cmath>
#include <algorithm>
#include <map>
#include <QIntValidator>
#include <vector>
#include <utility>

// #define kCalibratScale 10

// 取消闭环斜坡后的缓降兜底超时：位移一直到不了0%标定值（如反馈丢失/机械死区卡住）时强制停止
static constexpr int kRampCloseTimeoutMs = 30 * 1000;
// 判定到达0%开度的位置容差（0x6301原始位置刻度0~1000）
static constexpr int kZeroPosTolerance = 2;
// 到达0%后"位移不再变化"的稳定判定：连续 N 次轮询(200ms×N)位移变化 < 阈值，
// 才认为阀芯已静止、最后一包数据已收到，避免在位移仍在变化时提前结束。
static constexpr double kStablePosTol = 0.5;   // 位移稳定阈值(mm)
static constexpr int kStableNeeded = 3;         // 连续稳定次数(200ms×3≈600ms)
// 阶段"补发尾帧"相对设定时刻的提前量：尾帧落在 (设定时刻 - 本值)，
// 与下一阶段首帧（正好落在设定时刻）空出这段时间，避免两帧挤在同一毫秒。
static constexpr int kPhaseTailGuardMs = 100;
// 尾帧直发前，先把队列里残留的帧排空的上限（正常是立刻返回）
static constexpr int kTailDrainTimeoutMs = 50;
// 尾帧同步直写的重试参数：CAN_Write 遇到 TX 满会立即失败，单次直发可能丢帧
static constexpr int kTailRetryCount = 3;
static constexpr int kTailRetryIntervalMs = 10;
// 【临时方案开关】开环/往复的阶段补发帧改为"同步直写总线 + 重试"，不再走
// CanManager 队列。置 false 即回退到原来的队列发送。
// 原因：队列路径上 CAN_Write 返回 TX 满时，CanManager 因为 allow_retry=false
// 会把这一帧直接丢弃（不会回队重试），实测最后一个阶段末段的帧在总线上消失，
// 该阶段实际保持时长因此不足。直发能立刻拿到成功/失败并就地重试。
static constexpr bool kOpenLoopDirectSend = true;
// 闭环往复的补发周期：单片机侧按"每个阶段收到 12 条指令"校验，
// 开环用的 500ms 网格在 5s 内只能放下 11 条。455ms 网格 + 阶段加长
// kClosedLoopPhaseExtraMs(100ms) 后：阶段 5100ms，网格 0/455/.../5005
// 正好 12 帧且首帧→末帧跨度 ≈5005ms（设备侧量到的阶段时长够 5 秒），
// 末帧距下一阶段首帧还有 95ms，不会撞车。仅闭环生效；开环仍 500ms 网格。
static constexpr int kClosedLoopResendIntervalMs = 455;
// 闭环往复每阶段的加长量：设备按"首帧→末帧"量阶段时长，
// 5000ms 阶段里 12 帧只能铺到 4550ms（设备 log 实测 4.55s），
// 把阶段加长到 5100ms 让 12 帧铺满 5005ms。循环总周期相应变为 30.6s。
static constexpr int kClosedLoopPhaseExtraMs = 300;
// 界面"中位/工作位停留时间"的合法上限，防止误填超大值把循环拖死
static constexpr int kMaxStayTimeMs = 600000;

CalibrationPage::CalibrationPage(QWidget* parent)
    : QWidget(parent) {

    InitPage();
    qRegisterMetaType<DrawCurveInfo>("DrawCurveInfo");
    

    connect(this, &CalibrationPage::SendOpenLoopFinished, this, [this](){
        if (control_mode_ == ControlAction::kSawtooth) {
            // 锯齿波循环正常完成：回正按钮状态并停止
            sawtooth_wave_btn_->setChecked(false);
            emit SendStopReadNMTCmd();
            StopLoopCycle();
        } else if(cur_loop_mode_ == kOpenLoop) {
            cycle_btn_->setChecked(false);
            OnCycleBtnClicked(false);
        } else {
            motion_btn_->setChecked(false);
            OnPIDMotionBtnClicked(false);
        }

    });
}

void CalibrationPage::InitPage() {
    main_layout_ = new QHBoxLayout(this);

    auto left_layout = new QVBoxLayout();
    basic_info_bar_ = new BasicInfoBar(kVal, this);
    basic_info_bar_->SetChannelCountEnabledOnly(true);

    left_layout->addWidget(basic_info_bar_);
    left_layout->addWidget(CreateControlArea());
    left_layout->addWidget(CreatePIDSettingArea());
    left_layout->addWidget(CreateDisplacementArea());
    left_layout->addWidget(CreateSignalResponseArea());

    auto right_layout = new QVBoxLayout();
    right_layout->addWidget(CreateWaveformArea());

    main_layout_->addLayout(left_layout, 0.5);
    main_layout_->addLayout(right_layout, 0.5);
    connect(this, &CalibrationPage::SendInfoChanged, basic_info_bar_, &BasicInfoBar::OnChangeInfo);
    connect(CanManager::GetInstance(), &CanManager::SendTpdo2Position, this, &CalibrationPage::OnReadTpdo2Position);
    connect(CanManager::GetInstance(), &CanManager::SendTpdo3Current, this, &CalibrationPage::OnReadTpdo3Current);
    connect(this, &CalibrationPage::SendStopReadNMTCmd, CanManager::GetInstance(), &CanManager::OnStopNMTRead);

    InitPageTimer();
}

void CalibrationPage::InitBasicInfo(BasicInfo info) { basic_info_bar_->InitData(info); }

void CalibrationPage::SetChannelCount(const QString& channel_count) {
    basic_info_bar_->SetChannelCount(channel_count);
}

void CalibrationPage::InitPageTimer() {
    // 挂到 this：无 parent 的 QTimer 会泄漏，退出时永不析构
    stay_timer_1_ = new QTimer(this);
    stay_timer_2_ = new QTimer(this);
    connect(stay_timer_1_, &QTimer::timeout, this, &CalibrationPage::OnTimePushCmd);
    connect(stay_timer_2_, &QTimer::timeout, this, &CalibrationPage::OnTimePushCmd);

    ramp_close_timer_ = new QTimer(this);
    ramp_close_timer_->setInterval(200);
    connect(ramp_close_timer_, &QTimer::timeout, this, &CalibrationPage::OnRampCloseCheck);
}

void CalibrationPage::OnTimePushCmd() {
    const int side = curr_side_.load(std::memory_order_acquire);
    if (side == kSideNone) {
        return;
    }
    std::vector<uint8_t> cmd;
    {
        std::lock_guard<std::mutex> lk(cmd_mtx_);
        cmd = (side == kSideOne) ? cur_fa_val_1_cmd_ : cur_fa_val_2_cmd_;
    }
    if (cmd.empty()) return;    // 尚未初始化，跳过本周期

    CanManager::GetInstance()->PushCommand(
        CanCmdItem(GetRPDOCobId(), cmd, false, 0x00,
                   /*latest_value=*/true, /*allow_retry=*/false));
}

void CalibrationPage::InvalidateTpdoInfo() {
    std::lock_guard<std::mutex> lk(tpdo_mtx_);
    tpdo_2_info_.valid = false;
    tpdo_3_info_.valid = false;
}

void CalibrationPage::OpenTimer(LoopSide side) {
    // 新检测开始前清掉上一个阀残留的 TPDO 缓存，防止开头几帧
    // 把上一阀的结束位置画到当前阀的曲线上
    InvalidateTpdoInfo();
    curr_side_ = side;
    switch (side) {
    case kSideOne:
        stay_timer_1_->start(500);
        break;
    case kSideTwo:
        stay_timer_2_->start(500);
        break;
    break;    
    default:
        break;
    }
}

void CalibrationPage::CloseTimer(LoopSide side) {
    auto CloseT = [this](QTimer *timer){
        if(timer == nullptr) return;
        if(timer->isActive()) {
            timer->stop();
        }
    };

    switch (side) {
    case kSideOne:
        CloseT(stay_timer_1_);
        break;
    case kSideTwo:
        CloseT(stay_timer_2_);
        break;
    break;    
    default:
        break;
    }
    curr_side_ = kSideNone;
}

void CalibrationPage::resizeEvent(QResizeEvent* event)  {
    auto left_size = (width() - 40) / 2;
    basic_info_bar_->setFixedWidth(left_size);
    control_group_->setFixedWidth(left_size);
    pid_group_->setFixedWidth(left_size);
    displacement_group_->setFixedWidth(left_size);
    signal_group_->setFixedWidth(left_size);
    // waveform_group_->setFixedWidth(left_size);
    int table_col_width = (left_size - 100) / 5;
    for(int i = 0; i < displace_table_->columnCount(); i++) {
        displace_table_->setColumnWidth(i, table_col_width);
    }

    // 开环控制区

    auto btn_width = table_col_width - 5;
    output_cycle_1_edit_->setFixedWidth(btn_width);
    output_cycle_2_edit_->setFixedWidth(btn_width);
    cycle_count_edit_->setFixedWidth(btn_width);
    neutral_time_edit_->setFixedWidth(btn_width);
    work_time_edit_->setFixedWidth(btn_width);

    control_1_btn_->setFixedWidth(btn_width);
    control_2_btn_->setFixedWidth(btn_width);
    control_cur_1_btn_->setFixedWidth(btn_width);
    control_cur_2_btn_->setFixedWidth(btn_width);
    cycle_btn_->setFixedWidth(btn_width);

    // PID验证区
    p_edit_->setFixedWidth(btn_width);
    i_edit_->setFixedWidth(btn_width);
    d_edit_->setFixedWidth(btn_width);
    target_edit_->setFixedWidth(btn_width);
    ramp_edit_->setFixedWidth(btn_width);

    side_btn_->setFixedWidth(btn_width);
    step_btn_->setFixedWidth(btn_width);
    ramp_btn_->setFixedWidth(btn_width);
    motion_btn_->setFixedWidth(btn_width);
    save_pid_btn_->setFixedWidth(btn_width);
}

// Implementation for creating control area
QWidget* CalibrationPage::CreateControlArea() {
    control_group_ = new QGroupBox("一/二侧电流开环", this);
    control_group_->setObjectName("ControlGroup");

    auto main_layout = new QVBoxLayout(control_group_);

    auto output_cycle_1_label = new QLabel("位移输出占空比(%)");
    auto output_cycle_2_label = new QLabel("实际电流值(mA)");
    auto cycle_count_label = new QLabel("循环次数");
    auto neutral_time_label = new QLabel("中位停留时间(ms)");
    auto work_time_label = new QLabel("工作位停留时间(ms)");

    output_cycle_1_edit_ = new QLineEdit("10");
    output_cycle_1_edit_->setAlignment(Qt::AlignCenter);
    output_cycle_2_edit_ = new QLineEdit("300");
    output_cycle_2_edit_->setAlignment(Qt::AlignCenter);
    QRegExp rx("^(2000|[0-1]?\\d{1,3})$");
    QRegExpValidator *regVal = new QRegExpValidator(rx, output_cycle_2_edit_);
    output_cycle_2_edit_->setValidator(regVal);
    cycle_count_edit_ = new QLineEdit("2");
    cycle_count_edit_->setAlignment(Qt::AlignCenter);
    neutral_time_edit_ = new QLineEdit("1000");
    neutral_time_edit_->setAlignment(Qt::AlignCenter);
    work_time_edit_ = new QLineEdit("2000");
    work_time_edit_->setAlignment(Qt::AlignCenter);

    control_1_btn_ = new QPushButton("1 侧开环控制");
    control_1_btn_->setFixedHeight(30);
    control_1_btn_->setObjectName("ControlBtn");
    control_1_btn_->setCheckable(true);
    control_2_btn_ = new QPushButton("2 侧开环控制");
    control_2_btn_->setFixedHeight(30);
    control_2_btn_->setObjectName("ControlBtn");
    control_2_btn_->setCheckable(true);

    control_cur_1_btn_ = new QPushButton("1 侧电流开环控制");
    control_cur_1_btn_->setFixedHeight(30);
    control_cur_1_btn_->setObjectName("ControlBtn");
    control_cur_1_btn_->setCheckable(true);
    control_cur_2_btn_ = new QPushButton("2 侧电流开环控制");
    control_cur_2_btn_->setFixedHeight(30);
    control_cur_2_btn_->setMinimumWidth(150);
    control_cur_2_btn_->setObjectName("ControlBtn");
    control_cur_2_btn_->setCheckable(true);

    cycle_btn_ = new QPushButton("开环循环动作");
    cycle_btn_->setObjectName("CycleBtn");
    cycle_btn_->setFixedHeight(30);
    cycle_btn_->setCheckable(true);
    // cycle_btn_->setDisabled(true);

    auto grid_layout = new QGridLayout();

    grid_layout->addWidget(output_cycle_1_label, 0, 0, Qt::AlignCenter);
    grid_layout->addWidget(output_cycle_2_label, 0, 1, Qt::AlignCenter);
    grid_layout->addWidget(cycle_count_label, 0, 2, Qt::AlignCenter);
    grid_layout->addWidget(neutral_time_label, 0, 3, Qt::AlignCenter);
    grid_layout->addWidget(work_time_label, 0, 4, Qt::AlignCenter);
    grid_layout->addWidget(output_cycle_1_edit_, 1, 0, Qt::AlignCenter);
    grid_layout->addWidget(output_cycle_2_edit_, 1, 1, Qt::AlignCenter);
    grid_layout->addWidget(cycle_count_edit_, 1, 2, Qt::AlignCenter);
    grid_layout->addWidget(neutral_time_edit_, 1, 3, Qt::AlignCenter);
    grid_layout->addWidget(work_time_edit_, 1, 4, Qt::AlignCenter);
    grid_layout->addWidget(control_1_btn_, 2, 0, Qt::AlignCenter);
    grid_layout->addWidget(control_2_btn_, 2, 1, Qt::AlignCenter);
    grid_layout->addWidget(control_cur_1_btn_, 2, 2, Qt::AlignCenter);
    grid_layout->addWidget(control_cur_2_btn_, 2, 3, Qt::AlignCenter);
    grid_layout->addWidget(cycle_btn_, 2, 4, Qt::AlignCenter);    

    main_layout->addLayout(grid_layout);

    connect(control_1_btn_, &QPushButton::clicked, this, &CalibrationPage::OnControl1BtnClicked);
    connect(control_2_btn_, &QPushButton::clicked, this, &CalibrationPage::OnControl2BtnClicked);
    connect(control_cur_1_btn_, &QPushButton::clicked, this, &CalibrationPage::OnControlCur1BtnClicked);
    connect(control_cur_2_btn_, &QPushButton::clicked, this, &CalibrationPage::OnControlCur2BtnClicked);
    connect(cycle_btn_, &QPushButton::clicked, this, &CalibrationPage::OnCycleBtnClicked);

    return control_group_;
}

void CalibrationPage::ChangeLoopMode(LoopMode mode) {
    if(mode == cur_loop_mode_) {
        return;
    }
    std::vector<uint8_t> cmd;
    if(mode == kOpenLoop) {
        cmd = SDO_OPEN_LOOP_MODE_CMD;
    } else {
        cmd = SDO_CLOSE_LOOP_MODE_CMD;
    }
    CAN_MGR_PUSH_CMD(GetSDOCobId(), cmd);
    cur_loop_mode_ = mode;
}

void CalibrationPage::HandleControlEvent(bool checked, const ControlContext& ctx)
{
    // 记录当前模式，后续 OnTimePushCmd / 停止分支都会用到
    cur_loop_mode_ = ctx.loop_mode;

    CanDriver::GetInstance()->FlushBuffers();

    // ---------------- 停止 ----------------
    if (!checked) {
        control_mode_ = ControlAction::kActNone;
        // 取消闭环斜坡：不清定时器/绘图线程，接着周期下发0%目标（斜坡模式），
        // 位移到达标定的0%开度后再停止发送，避免直接按阶跃形式回到中位
        if (ctx.need_ramp_close) {
            CanManager::GetInstance()->BeginEpoch();
            StartRampClose(ctx.side, ctx.close_cmd);
            return;
        }
        CloseTimer(ctx.side);
        CanManager::GetInstance()->BeginEpoch();
        if (ctx.side == kSideOne) {
            cur_fa_val_1_cmd_ = ctx.close_cmd;
        } else if (ctx.side == kSideTwo) {
            cur_fa_val_2_cmd_ = ctx.close_cmd;
        }

        CAN_MGR_PUSH_CMD(GetRPDOCobId(), ctx.close_cmd);
        // QThread::msleep(200);
        // CAN_MGR_PUSH_CMD(NMT_COB_ID, NMT_CLOSE_READ_CMD);
        emit SendStopReadNMTCmd();
        StopDrawThread();
        // emit SendStopReadNMTCmd();
        return;
    }

    // ---------------- 启动 ----------------
    CanManager::GetInstance()->BeginEpoch();
    CAN_MGR_PUSH_CMD(NMT_COB_ID, NMT_READ_VALUE_CMD);

    // 闭环时下发 PID
    if (ctx.need_set_pid) {
        SetPIDParam();
    }

    // 斜坡响应：先下发RPDO2斜坡类型（只发一次），再周期发RPDO1目标值
    if (!ctx.rpdo2_cfg_cmd.empty()) {
        CAN_MGR_PUSH_CMD(GetRPDO2CobId(), ctx.rpdo2_cfg_cmd);
    }

    // 保存命令帧
    if (ctx.side == kSideOne) {
        cur_fa_val_1_cmd_ = SetTargetCMDValue(ctx.target_cmd, ctx.value, ctx.factor);
    } else if (ctx.side == kSideTwo) {
        cur_fa_val_2_cmd_ = SetTargetCMDValue(ctx.target_cmd, ctx.value, ctx.factor);
    }

    StartDrawThread();
    OpenTimer(ctx.side);
}

// Implementation for control 1 button click
void CalibrationPage::OnControl1BtnClicked(bool checked) {
    if (IsRampClosing()) {
        control_1_btn_->setChecked(false);
        return;
    }
    if (checked && control_2_btn_->isChecked()) {
        control_2_btn_->setChecked(false);
        OnControl2BtnClicked(false);
    }

    ControlContext ctx;
    ctx.side = kSideOne;
    ctx.value = output_cycle_1_edit_->text().toInt();
    ctx.target_cmd = SDO_PWM_OPEN_1_VALUE_CMD;
    ctx.close_cmd = SDO_WRITE_CLOSE_1_CMD;
    ctx.factor = 10;
    ctx.loop_mode = kOpenLoop;

    control_mode_ = ControlAction::kControlSide1;
    HandleControlEvent(checked, ctx);
}

// Implementation for control 2 button click
void CalibrationPage::OnControl2BtnClicked(bool checked) {
    if (IsRampClosing()) {
        control_2_btn_->setChecked(false);
        return;
    }
    if (checked && control_1_btn_->isChecked()) {
        control_1_btn_->setChecked(false);
        OnControl1BtnClicked(false);
    }

    ControlContext ctx;
    ctx.side = kSideTwo;
    ctx.value = output_cycle_1_edit_->text().toInt();
    ctx.target_cmd = SDO_PWM_OPEN_2_VALUE_CMD;
    ctx.close_cmd = SDO_WRITE_CLOSE_2_CMD;
    ctx.factor = 10;
    ctx.loop_mode = kOpenLoop;

    control_mode_ = ControlAction::kControlSide2;
    HandleControlEvent(checked, ctx);
}

// 1侧流量开环控制
void CalibrationPage::OnControlCur1BtnClicked(bool checked) {
    if (IsRampClosing()) {
        control_cur_1_btn_->setChecked(false);
        return;
    }
    if (checked && control_cur_2_btn_->isChecked()) {
        control_cur_2_btn_->setChecked(false);
        OnControlCur2BtnClicked(false);
    }
    auto real_cur = output_cycle_2_edit_->text().toInt();
    if(real_cur > 630) {
        QMessageBox::warning(this, tr("范围警告"), tr("实际电流值超出范围！\n有效范围：0 ~ 630"));
        control_cur_1_btn_->setChecked(false);
        return;
    }

    ControlContext ctx;
    ctx.side = kSideOne;
    ctx.value = real_cur;
    ctx.target_cmd = SDO_CUR_OPEN_1_VALUE_CMD;
    ctx.close_cmd = SDO_WRITE_CLOSE_1_CMD;
    ctx.factor = 1;
    ctx.loop_mode = kOpenLoop;

    control_mode_ = ControlAction::kControlCurr1;
    HandleControlEvent(checked, ctx);
}

// 2侧流量开环控制
void CalibrationPage::OnControlCur2BtnClicked(bool checked) {
    if (IsRampClosing()) {
        control_cur_2_btn_->setChecked(false);
        return;
    }
    if (checked && control_cur_1_btn_->isChecked()) {
        control_cur_1_btn_->setChecked(false);
        OnControlCur1BtnClicked(false);
    }
    auto real_cur = output_cycle_2_edit_->text().toInt();
    if(real_cur > 630) {
        QMessageBox::warning(this, tr("范围警告"), tr("实际电流值超出范围！\n有效范围：0 ~ 630"));
        control_cur_2_btn_->setChecked(false);
        return;
    }
    ControlContext ctx;
    ctx.side = kSideTwo;
    ctx.value = real_cur;
    ctx.target_cmd = SDO_CUR_OPEN_2_VALUE_CMD;
    ctx.close_cmd = SDO_WRITE_CLOSE_2_CMD;
    ctx.factor = 1;
    ctx.loop_mode = kOpenLoop;

    control_mode_ = ControlAction::kControlCurr2;
    HandleControlEvent(checked, ctx);
}

// Implementation for cycle button click
void CalibrationPage::OnCycleBtnClicked(bool checked) {
    if (IsRampClosing()) {
        cycle_btn_->setChecked(false);
        return;
    }
    if (checked && sawtooth_wave_btn_ && sawtooth_wave_btn_->isChecked()) {
        sawtooth_wave_btn_->setChecked(false);
        emit SendStopReadNMTCmd();
        StopLoopCycle();
    }
    cur_loop_mode_ = kOpenLoop;
    std::cout << "cycle clicked, checked:" << checked << std::endl;
    if (!checked) {
        StopLoopCycle();
        // CAN_MGR_PUSH_CMD(NMT_COB_ID, NMT_CLOSE_READ_CMD);
        emit SendStopReadNMTCmd();
        return;
    } else {
        // ChangeLoopMode(kOpenLoop);
        // CAN_MGR_PUSH_CMD(GetSDOCobId(), SDO_OPEN_LOOP_MODE_CMD);
    }

    if (!StartLoopCycle()) {
        // 启动失败，将按钮恢复为未选中，避免状态误导
        cycle_btn_->setChecked(false);
        return;
    }
    control_mode_ = ControlAction::kOpenCycle;
}

bool CalibrationPage::StartLoopCycle() {
    // 已经在运行，禁止重复启动
    if (is_open_running_.load() || open_loop_thread_ != nullptr) {
        return false;
    }
    CloseTimer(kSideOne);
    CloseTimer(kSideTwo);

    // 新一次运行清掉上一轮的阶段标记：m_time 跨运行累计，旧标记会落在
    // 本次曲线中间，看起来就是"标记位置不对/阶段已切线还没出来"。
    if (m_wavePlot) {
        m_wavePlot->clearMarkers();
    }

    is_open_running_.store(true);
    open_loop_thread_ = QThread::create([this]() {
        ExecuteLoopCycle();
    });
    open_loop_thread_->start();

    return true;
}

void CalibrationPage::StopLoopCycle() {
    if (is_stopping_.exchange(true)) return;

    stop_requested_.store(true);            // 原子写
    is_open_running_.store(false);
    cv_.notify_all();                       // 立刻唤醒 WaitAndResend

    if(draw_curve_running_.load()) {
        StopDrawThread();
    }

    if (open_loop_thread_ != nullptr) {
        open_loop_thread_->wait();
        delete open_loop_thread_;
        open_loop_thread_ = nullptr;
    }

    stop_requested_.store(false);           // 原子写，为下次启动复位
    is_stopping_.store(false);
    control_mode_ = ControlAction::kActNone;
}

bool CalibrationPage::WaitCommandsDrained(int timeout_ms) {
    using clock = std::chrono::steady_clock;
    const auto deadline = clock::now() + std::chrono::milliseconds(timeout_ms);
    auto interrupted = [this]() {
        return stop_requested_.load(std::memory_order_acquire)
            || !is_open_running_.load(std::memory_order_acquire);
    };

    while (CanManager::GetInstance()->CommandCount() > 0) {
        if (interrupted()) return false;
        if (clock::now() >= deadline) return false;
        std::unique_lock<std::mutex> lock(cv_mtx_);
        cv_.wait_for(lock, std::chrono::milliseconds(5), interrupted);
    }
    return true;
}

void CalibrationPage::OnCloseControl() {
    switch (control_mode_) {
    case ControlAction::kControlSide1:
        control_1_btn_->setChecked(false);
        OnControl1BtnClicked(false);
        break;
    case ControlAction::kControlSide2:
        control_2_btn_->setChecked(false);
        OnControl2BtnClicked(false);
        break;
    case ControlAction::kControlCurr1:
        control_cur_1_btn_->setChecked(false);
        OnControlCur1BtnClicked(false);
        break;
    case ControlAction::kControlCurr2:
        control_cur_2_btn_->setChecked(false);
        OnControlCur2BtnClicked(false);
        break;
    case ControlAction::kOpenCycle:
        cycle_btn_->setChecked(false);
        OnCycleBtnClicked(false);
        break;
    case ControlAction::kCloseStep:
        step_btn_->setChecked(false);
        OnPIDStepBtnClicked(false);
        break;    
    case ControlAction::kCloseRamp:
        ramp_btn_->setChecked(false);
        OnPIDRampBtnClicked(false);
        break;
    case ControlAction::kMotionActive:
        motion_btn_->setChecked(false);
        OnPIDMotionBtnClicked(false);
        break;
    case ControlAction::kCalib:
    case ControlAction::kConfirmCalib:
        StopCalib();
        return;
    default:
        break;
    }
}

void CalibrationPage::ForceStopForExit() {
    // 先按当前模式停掉对应的控制动作（与故障弹窗时的停止路径一致）
    OnCloseControl();
    // 兜底：无论上面是否命中，把所有后台活动停干净（幂等）
    StopLoopCycle();        // 停循环线程，内部会一并停绘图线程
    StopDrawThread();
    CloseTimer(kSideOne);   // 停 stay 定时器 1
    CloseTimer(kSideTwo);   // 停 stay 定时器 2，curr_side_ 置 None
    if (ramp_close_timer_ && ramp_close_timer_->isActive()) {
        ramp_close_timer_->stop();
    }
}

void CalibrationPage::ExecuteLoopCycle() {
// TODO:
    // 锯齿波：独立时序（0→目标斜坡上升→工作位停留→0斜坡下降→中位停留，循环），
    // 复用本线程的 is_open_running_/stop_requested_ 控制机制
    if (control_mode_ == ControlAction::kSawtooth) {
        ExecuteSawtoothCycle();
        return;
    }
    int percent_1, percent_2, cycle_count, neutral_stay_time, work_stay_time, factor;
    std::array<uint8_t, 8> send_target_1_cmd, send_target_2_cmd;
    if(cur_loop_mode_ == kOpenLoop) {
        percent_1 = output_cycle_1_edit_->text().toInt();
        percent_2 = output_cycle_1_edit_->text().toInt();
        // 停留时间按界面设定值执行：非法/越界输入钳到 [0, 600000]ms，
        // 循环次数至少 1 次，避免手填 0 或负数时循环直接跳过
        cycle_count = qBound(1, cycle_count_edit_->text().toInt(), 1000);
        neutral_stay_time = qBound(0, neutral_time_edit_->text().toInt(), kMaxStayTimeMs);
        work_stay_time    = qBound(0, work_time_edit_->text().toInt(), kMaxStayTimeMs);
        send_target_1_cmd = SDO_PWM_OPEN_1_VALUE_CMD;
        send_target_2_cmd = SDO_PWM_OPEN_2_VALUE_CMD;
        cur_fa_val_1_cmd_ = SDO_WRITE_CLOSE_1_CMD;
        cur_fa_val_2_cmd_ = SDO_WRITE_CLOSE_1_CMD;   // 初始状态，公用一个传感器，只能发1不发2，发2不发1     
        factor = 10;
    } else {
        percent_1 = target_edit_->text().toInt();
        percent_2 = target_edit_->text().toInt();
        cycle_count = 1;
        // 【修改】闭环阶段加长 kClosedLoopPhaseExtraMs：设备按"首帧→末帧"量
        // 阶段时长，5000ms 阶段 12 帧只能铺到 ~4550ms（设备 log 实测 4.55s）；
        // 加长到 5100ms 后 455ms 网格 12 帧铺满 0..5005ms，跨度够 5 秒。
        neutral_stay_time = kCloseCycleWaitTime * 1000 + kClosedLoopPhaseExtraMs;
        work_stay_time    = kCloseCycleWaitTime * 1000 + kClosedLoopPhaseExtraMs;
        send_target_1_cmd = SDO_SEND_TARGET_1_VALUE_CMD;
        send_target_2_cmd = SDO_SEND_TARGET_2_VALUE_CMD;
        cur_fa_val_1_cmd_ = SDO_STOP_1_CMD;
        cur_fa_val_2_cmd_ = SDO_STOP_1_CMD; // 初始状态，公用一个传感器，只能发1不发2，发2不发1  
        factor = 1;
    }
    int target_value_1 = percent_1 * 10; // = percent_1 / 100 * 1000;
    int target_value_2 = percent_2 * 10; // = percent_2 / 100 * 1000;

    // 循环次数
    int loop_count = 0;
    CAN_MGR_PUSH_CMD(NMT_COB_ID, NMT_READ_VALUE_CMD);
    WaitCommandsDrained();
    if(!draw_curve_running_.load()) {
        StartDrawThread();
    }
    while(is_open_running_.load() && loop_count < cycle_count) {
        if(stop_requested_) {
            break;
        }
        if (!RunOpenLoopSide(kSideOne, percent_1, send_target_1_cmd,
                             neutral_stay_time, work_stay_time, factor)) break;
        if (!RunOpenLoopSide(kSideTwo, percent_2, send_target_2_cmd,
                             neutral_stay_time, work_stay_time, factor)) break;

        loop_count++;
        qDebug() << "-------一个循环结束-------";
    }

    if (is_open_running_.load()) {   // 正常完成
        emit SendOpenLoopFinished();
    }
    // CAN_CLEAR_BUFF
    // CanDriver::GetInstance()->FlushRxBuffer();
}

// ------------------------------------------------------------------
// 发送一帧开环指令
// ------------------------------------------------------------------
bool CalibrationPage::PushOpenLoopCmd(LoopSide side,
                                      const std::array<uint8_t, 8>& target_cmd,
                                      int percent, int factor)
{
    // 先在锁外算好，缩短持锁时间
    std::vector<uint8_t> cmd = SetTargetCMDValue(target_cmd, percent, factor);
    {
        std::lock_guard<std::mutex> lk(cmd_mtx_);
        if (side == kSideOne) {
            cur_fa_val_1_cmd_ = cmd;
        } else if (side == kSideTwo) {
            cur_fa_val_2_cmd_ = cmd;
        }
    }

    if (kOpenLoopDirectSend) {
        // 【临时方案】同步直写总线 + 失败重试。
        // 帧不进队列 → 不会被下一阶段首帧的 latest_value 覆盖删掉，
        // 也不会被 BeginEpoch() 清空；失败能立刻感知并重试。
        return CanDriver::GetInstance()->SendCmdWithRetry(
                   GetRPDOCobId(), cmd, kTailRetryCount, kTailRetryIntervalMs);
    }

    // 原逻辑：latest_value=true：新帧覆盖队列中同 cobId 的旧帧，杜绝跨阶段补发；
    //        allow_retry=false：周期刷新帧失败不回队，等下一周期即可。
    CanManager::GetInstance()->PushCommand(
        CanCmdItem(GetRPDOCobId(), cmd, false, 0x00,
                   /*latest_value=*/true, /*allow_retry=*/false));
    return true;
}

// ------------------------------------------------------------------
// 边等待、边重发
// ------------------------------------------------------------------
bool CalibrationPage::WaitAndResend(int total_ms, LoopSide side,
                                    const std::array<uint8_t, 8>& target_cmd,
                                    int percent, int factor)
{
    using clock = std::chrono::steady_clock;

    auto interrupted = [this]() {
        return stop_requested_.load(std::memory_order_acquire)
            || !is_open_running_.load(std::memory_order_acquire);
    };

    const auto t0       = clock::now();
    const auto deadline = t0 + std::chrono::milliseconds(total_ms);
    const double t0_plot = CurrentPlotTime();   // 阶段起点在绘图时间轴上的位置

    // 【修复】阶段时序严格按界面设定值（开环的 中位/工作位停留时间、闭环的固定 5s）：
    //   1) 周期补发：0 / I / 2I / ...（最后一个严格小于设定时刻的网格点）
    //   2) 尾帧（本阶段"多加的那一帧"）：在 设定时刻 - kPhaseTailGuardMs 处【同步直发】。
    // 尾帧为什么必须直发：之前把它塞进 CanManager 队列，下一阶段的首帧以
    //   latest_value=true 入队时会先把同 cobId 的旧帧从队列里删掉，尾帧排队期间
    //   正好被顶掉 → 总线上每个阶段只测到 4.5s（每阶段少一帧）。
    // 尾帧为什么必须提前（不能压在设定时刻）：设定时刻同时也是下一阶段首帧的
    //   时刻，两帧挤在同一毫秒会让设备串口日志吞掉一帧（日志里 78ms 间隔的两帧
    //   都能正常打印，说明能分辨的最小间隔远小于 500ms，撞车才是丢帧原因）。
    const long long total = static_cast<long long>(total_ms);
    if (total <= 0) {                       // 设定时间 <= 0：只发一帧
        PushOpenLoopCmd(side, target_cmd, percent, factor);
        std::unique_lock<std::mutex> lock(cv_mtx_);
        cv_.wait_for(lock, std::chrono::milliseconds(kPhaseTailGuardMs), interrupted);
        return !interrupted();
    }

    // 补发周期按模式选择：
    //   闭环往复 → 455ms（单片机按"每 5s 阶段 12 条指令"校验，500ms 网格只有 11 条）
    //   开环循环 → 500ms（保持原行为，按界面设定的停留时长走网格+尾帧）
    // cur_loop_mode_ 在 worker 启动前（OnPIDMotionBtnClicked / StartLoopCycle）已写好。
    const long long interval =
        (cur_loop_mode_ == kClosedLoop)
            ? static_cast<long long>(kClosedLoopResendIntervalMs)
            : static_cast<long long>(kResendIntervalMs);

    // 周期补发的最后一个网格点（严格小于设定时刻；尾帧在其之后单独直发）
    const long long last_grid =
        ((total - 1) / interval) * interval;

    long long seq = 0;
    int sent_ok = 0, sent_fail = 0;
    while (!interrupted()) {
        const long long offset = seq * interval;
        if (offset > last_grid) break;

        const auto next = t0 + std::chrono::milliseconds(offset);
        const auto now  = clock::now();
        if (next > now) {
            std::unique_lock<std::mutex> lock(cv_mtx_);
            cv_.wait_until(lock, next, interrupted);
            if (interrupted()) break;
        }

        if (PushOpenLoopCmd(side, target_cmd, percent, factor)) ++sent_ok;
        else                                                  ++sent_fail;
        ++seq;
    }

    // 尾帧时刻：设定时刻 - kPhaseTailGuardMs（5s → 4900ms，1s → 900ms）
    long long tail_at = total - kPhaseTailGuardMs;
    const bool need_tail = (tail_at > last_grid);   // 必须严格晚于最后一个网格帧
    if (!need_tail) tail_at = total;                // 设定时间过短：不再单独补尾帧

    bool tail_ok = false;
    if (need_tail && !interrupted()) {
        // 等到尾帧时刻
        while (!interrupted()) {
            const auto remain = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    (t0 + std::chrono::milliseconds(tail_at)) - clock::now());
            if (remain.count() <= 0) break;
            const long long wait_ms = (remain.count() < kPhaseTailGuardMs)
                                          ? remain.count() : kPhaseTailGuardMs;
            std::unique_lock<std::mutex> lock(cv_mtx_);
            cv_.wait_for(lock, std::chrono::milliseconds(wait_ms), interrupted);
        }

        if (!interrupted()) {
            // 先把队列里可能残留的帧排空，避免尾帧被排在它前面的旧帧挤到后面
            WaitCommandsDrained(kTailDrainTimeoutMs);
            // 同步直写总线（带重试：CAN_Write 遇 TX 满会立即失败），不进队列 → 不会被删
            const std::vector<uint8_t> cmd = SetTargetCMDValue(target_cmd, percent, factor);
            tail_ok = CanDriver::GetInstance()->SendCmdWithRetry(
                          GetRPDOCobId(), cmd, kTailRetryCount, kTailRetryIntervalMs);
            ++seq;
        }
    }

    // 等到达设定时刻再切下一阶段（尾帧已在本阶段内发出，不额外拖长阶段）
    while (!interrupted()) {
        const auto remain = std::chrono::duration_cast<std::chrono::milliseconds>(
                                deadline - clock::now());
        if (remain.count() <= 0) break;
        const long long wait_ms = (remain.count() < kPhaseTailGuardMs)
                                      ? remain.count() : kPhaseTailGuardMs;
        std::unique_lock<std::mutex> lock(cv_mtx_);
        cv_.wait_for(lock, std::chrono::milliseconds(wait_ms), interrupted);
    }

    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             clock::now() - t0).count();
    qDebug() << "[WaitAndResend] side=" << static_cast<int>(side)
             << " want=" << total_ms << "ms real=" << elapsed << "ms"
             << " interval=" << static_cast<int>(interval) << "ms"
             << " frames=" << seq << " ok=" << sent_ok << " fail=" << sent_fail
             << " tail@" << (need_tail ? tail_at : -1) << "ms ok=" << tail_ok
             << " plot=[" << QString::number(t0_plot, 'f', 2) << ","
             << QString::number(CurrentPlotTime(), 'f', 2) << "]";

    // 被提前中断时把"谁停的"打出来，便于区分是主动停止还是异常
    if (interrupted()) {
        qDebug() << "[WaitAndResend] 提前中断 side=" << static_cast<int>(side)
                 << " want=" << total_ms << "ms real=" << elapsed << "ms"
                 << " stop_requested=" << stop_requested_.load(std::memory_order_acquire)
                 << " running=" << is_open_running_.load(std::memory_order_acquire)
                 << " stopping=" << is_stopping_.load(std::memory_order_acquire)
                 << " control_mode=" << control_mode_;
    }

    return !interrupted();
}

// ------------------------------------------------------------------
// 单侧完整时序：中位 → 工作位 → 中位
// ------------------------------------------------------------------
bool CalibrationPage::RunOpenLoopSide(LoopSide side, int percent,
                                      const std::array<uint8_t, 8>& target_cmd,
                                      int neutral_ms, int work_ms, int factor)
{
    curr_side_.store(side, std::memory_order_release);
    const char *tag = (side == kSideOne) ? "1" : "2";
    // 【修改】阶段隔离只在"换侧"时做一次：清掉上一侧残留的 RPDO1 帧并作废其纪元。
    // 同一侧的中位/工作位/中位之间不再清队列——旧实现在每个阶段前都 BeginEpoch()，
    // 会把 WaitAndResend() 在阶段截止时刻补发的末帧直接丢掉，导致每个阶段在
    // 总线上少维持一个重发周期（5s 实测只有 4s）。
    // 同 cobId 的旧帧由 latest_value=true 保证被新帧取代，不会跨阶段冒出来。
    CanManager::GetInstance()->BeginEpoch();

    // 阶段名带绘图时间轴时刻，方便和波形图上的标记线一一对账：
    // 两条标记线的间距 == 该阶段的实际指令时长
    // 【标记时序】打标记前先把 CanManager 队列排空：保证上一阶段的全部指令
    // 都已真正执行完，才允许标记下一阶段开始。
    qDebug() << tag << " 中位停留： " << neutral_ms / 1000 << "s"
             << " plot_t=" << QString::number(CurrentPlotTime(), 'f', 2);
    WaitCommandsDrained(kTailDrainTimeoutMs);
    emit SendPhaseMark(QString("%1侧 中位").arg(tag), CurrentPlotTime());
    if (!WaitAndResend(neutral_ms, side, target_cmd, 0, factor)) return false;

    qDebug() << tag << " 工作位停留： " << work_ms / 1000 << "s"
             << " plot_t=" << QString::number(CurrentPlotTime(), 'f', 2);
    WaitCommandsDrained(kTailDrainTimeoutMs);
    emit SendPhaseMark(QString("%1侧 工作位").arg(tag), CurrentPlotTime());
    if (!WaitAndResend(work_ms, side, target_cmd, percent, factor)) return false;

    qDebug() << tag << " 中位停留： " << neutral_ms / 1000 << "s"
             << " plot_t=" << QString::number(CurrentPlotTime(), 'f', 2);
    WaitCommandsDrained(kTailDrainTimeoutMs);
    emit SendPhaseMark(QString("%1侧 中位").arg(tag), CurrentPlotTime());
    if (!WaitAndResend(neutral_ms, side, target_cmd, 0, factor)) return false;

    // 给本侧曲线打 gap：同侧跨周期不连线（避免长斜线）；
    // 换侧衔接由 QWavePlot::drawSideBridges 用短线连接（视觉连续）
    emit SendMarkGapSideCurves(static_cast<int>(side));

    return true;
}

// ------------------------------------------------------------------
// 锯齿波单侧完整时序：0% →(斜坡上升)→ 目标值(工作位停留) →(斜坡下降)→ 0%(中位停留)
// 设备按 RPDO2 斜率限制型斜坡自动过渡，上位机只下发阶段目标值并等待。
// ------------------------------------------------------------------
bool CalibrationPage::RunSawtoothSide(LoopSide side, int percent, int ramp_ms,
                                      int work_stay, int neutral_stay)
{
    curr_side_.store(side, std::memory_order_release);
    const char *tag = (side == kSideOne) ? "1" : "2";
    const std::array<uint8_t, 8> target_cmd =
        (side == kSideOne) ? SDO_SEND_TARGET_1_VALUE_CMD : SDO_SEND_TARGET_2_VALUE_CMD;
    CanManager::GetInstance()->BeginEpoch();

    // 上升阶段：下发目标值，设备按斜坡时间从 0 升到目标；等待 斜坡时间+工作位停留
    WaitCommandsDrained(kTailDrainTimeoutMs);
    emit SendPhaseMark(QString("%1侧 上升").arg(tag), CurrentPlotTime());
    qDebug() << tag << " 锯齿上升: ramp=" << ramp_ms << "ms work_stay=" << work_stay << "ms"
             << " target=" << percent << " plot_t=" << QString::number(CurrentPlotTime(), 'f', 2);
    if (!WaitAndResend(ramp_ms + work_stay, side, target_cmd, percent, 1)) return false;

    // 下降阶段：下发 0，设备按斜坡时间从目标降到 0；等待 斜坡时间+中位停留
    WaitCommandsDrained(kTailDrainTimeoutMs);
    emit SendPhaseMark(QString("%1侧 下降").arg(tag), CurrentPlotTime());
    qDebug() << tag << " 锯齿下降: ramp=" << ramp_ms << "ms neutral_stay=" << neutral_stay << "ms"
             << " plot_t=" << QString::number(CurrentPlotTime(), 'f', 2);
    if (!WaitAndResend(ramp_ms + neutral_stay, side, target_cmd, 0, 1)) return false;

    // 锯齿波每周期都回到 0% 中位，周期之间不打 gap——同一曲线末点直连下周期
    // 首点是 0→0 的水平线，视觉上就是连续锯齿、无间隔也无斜线
    return true;
}
// Implementation for creating PID setting area
QWidget* CalibrationPage::CreatePIDSettingArea() {
    pid_group_ = new QGroupBox("PID参数调试区", this);
    pid_group_->setObjectName("PIDGroup");

    auto main_layout = new QVBoxLayout(pid_group_);

    auto p_label = new QLabel("P 比例参数");
    auto i_label = new QLabel("I 积分参数");
    auto d_label = new QLabel("D 微分参数");
    auto target_label = new QLabel("目标值");
    auto ramp_label = new QLabel("斜坡时间(ms)");

    p_edit_ = new QLineEdit("1.0");
    p_edit_->setAlignment(Qt::AlignCenter);
    i_edit_ = new QLineEdit("0.1");
    i_edit_->setAlignment(Qt::AlignCenter);
    d_edit_ = new QLineEdit("0.01");
    d_edit_->setAlignment(Qt::AlignCenter);
    target_edit_ = new QLineEdit("100");
    target_edit_->setAlignment(Qt::AlignCenter);
    ramp_edit_ = new QLineEdit("8000");
    ramp_edit_->setAlignment(Qt::AlignCenter);

    side_btn_ = new QPushButton("1 侧");
    side_btn_->setObjectName("ResponceBtn");
    side_btn_->setFixedHeight(30);
    step_btn_ = new QPushButton("闭环阶跃响应");
    step_btn_->setObjectName("ResponceBtn");
    step_btn_->setFixedHeight(30);
    step_btn_->setCheckable(true);
    ramp_btn_ = new QPushButton("闭环斜坡响应");
    ramp_btn_->setObjectName("ResponceBtn");
    ramp_btn_->setFixedHeight(30);
    ramp_btn_->setCheckable(true);
    motion_btn_ = new QPushButton("往复动作");
    motion_btn_->setObjectName("CycleBtn");
    motion_btn_->setFixedHeight(30);
    motion_btn_->setCheckable(true);
    save_pid_btn_ = new QPushButton("保存PID参数");
    save_pid_btn_->setObjectName("CycleBtn");
    save_pid_btn_->setFixedHeight(30);

    auto grid_layout = new QGridLayout();

    grid_layout->addWidget(p_label, 0, 0, Qt::AlignCenter);
    grid_layout->addWidget(i_label, 0, 1, Qt::AlignCenter);
    grid_layout->addWidget(d_label, 0, 2, Qt::AlignCenter);
    grid_layout->addWidget(target_label, 0, 3, Qt::AlignCenter);
    grid_layout->addWidget(ramp_label, 0, 4, Qt::AlignCenter);
    grid_layout->addWidget(p_edit_, 1, 0, Qt::AlignCenter);
    grid_layout->addWidget(i_edit_, 1, 1, Qt::AlignCenter);
    grid_layout->addWidget(d_edit_, 1, 2, Qt::AlignCenter);
    grid_layout->addWidget(target_edit_, 1, 3, Qt::AlignCenter);
    grid_layout->addWidget(ramp_edit_, 1, 4, Qt::AlignCenter);
    grid_layout->addWidget(side_btn_, 2, 0, Qt::AlignCenter);
    grid_layout->addWidget(step_btn_, 2, 1, Qt::AlignCenter);
    grid_layout->addWidget(ramp_btn_, 2, 2, Qt::AlignCenter);
    grid_layout->addWidget(motion_btn_, 2, 3, Qt::AlignCenter);
    grid_layout->addWidget(save_pid_btn_, 2, 4, Qt::AlignCenter);

    main_layout->addLayout(grid_layout);

    connect(side_btn_, &QPushButton::clicked, this, &CalibrationPage::OnPIDSideBtnClicked);
    connect(step_btn_, &QPushButton::clicked, this, &CalibrationPage::OnPIDStepBtnClicked);
    connect(ramp_btn_, &QPushButton::clicked, this, &CalibrationPage::OnPIDRampBtnClicked);
    connect(motion_btn_, &QPushButton::clicked, this, &CalibrationPage::OnPIDMotionBtnClicked);
    connect(save_pid_btn_, &QPushButton::clicked, this, &CalibrationPage::OnPIDSaveBtnClicked);

    return pid_group_;
}

bool CalibrationPage::IsOnSideControl1() {
    return on_side_1_;
}

void CalibrationPage::OnPIDSideBtnClicked() {
    on_side_1_ = !on_side_1_;
    auto txt = on_side_1_ ? QString("1 侧") : QString("2 侧");
    side_btn_->setText(txt);
}

void CalibrationPage::SetPIDParam() {
    SetPIDParamForSide(IsOnSideControl1());
}

void CalibrationPage::SetPIDParamForSide(bool side_one) {
    double p_v = p_edit_->text().toDouble();
    double i_v = i_edit_->text().toDouble();
    double d_v = d_edit_->text().toDouble();
    std::vector<CanCmdItem> cmds;
    if(side_one) {
        cmds = {
            {GetSDOCobId(), SetPIDCMDValue(SDO_WRITE_PID_1_P_CMD, p_v), true, CUR_STAY_ID},
            {GetSDOCobId(), SetPIDCMDValue(SDO_WRITE_PID_1_I_CMD, i_v), true, CUR_STAY_ID},
            {GetSDOCobId(), SetPIDCMDValue(SDO_WRITE_PID_1_D_CMD, d_v), true, CUR_STAY_ID}
        };
    } else {
        cmds = {
            {GetSDOCobId(), SetPIDCMDValue(SDO_WRITE_PID_2_P_CMD, p_v), true, CUR_STAY_ID},
            {GetSDOCobId(), SetPIDCMDValue(SDO_WRITE_PID_2_I_CMD, i_v), true, CUR_STAY_ID},
            {GetSDOCobId(), SetPIDCMDValue(SDO_WRITE_PID_2_D_CMD, d_v), true, CUR_STAY_ID}
        };
    }
    qDebug() << "SetPIDParamForSide: "<<cmds.size();
    CAN_MGR_PUSH_CMDS(cmds);
}


void CalibrationPage::SetTargetOpening() {
    // 开度已改为 X 轴选项（不再是 Y 轴曲线模式），无轴上目标开度标记可画。
    // 目标开度仍通过 target_edit_ 下发控制，这里仅保留接口兼容
}
// 闭环阶跃
void CalibrationPage::OnPIDStepBtnClicked(bool checked) {
    qDebug() << "OnPIDStepBtnClicked: "<<checked;
    if (IsRampClosing()) {
        // 斜坡缓降未完成，禁止其他操作
        step_btn_->setChecked(false);
        return;
    }
    if (checked && sawtooth_wave_btn_ && sawtooth_wave_btn_->isChecked()) {
        sawtooth_wave_btn_->setChecked(false);
        emit SendStopReadNMTCmd();
        StopLoopCycle();
    }
    if (checked && ramp_btn_->isChecked()) {
        ramp_btn_->setChecked(false);
        // 切换到阶跃：立即停止斜坡，不走缓降流程
        StopRampResponse(false);
    }

    if (checked) {
        // 每次阶跃前先清除斜坡，防止仍按斜坡形式到达目标值
        CAN_MGR_PUSH_CMD(GetRPDO2CobId(), SDO_RPDO2_CLEAN_RAMP_CMD);
    }

    ControlContext ctx;
    ctx.side        = IsOnSideControl1() ? kSideOne : kSideTwo;
    ctx.value       = target_edit_->text().toInt();
    ctx.target_cmd  = (ctx.side == kSideOne) ? SDO_SEND_TARGET_1_VALUE_CMD
                                             : SDO_SEND_TARGET_2_VALUE_CMD;
    ctx.close_cmd = (ctx.side == kSideOne) ? SDO_STOP_1_CMD
                                           : SDO_STOP_2_CMD;
    ctx.factor      = 1;
    ctx.loop_mode   = kClosedLoop;
    // 闭环阶跃不再下发PID修改：PID仅在"保存PID参数"按钮按下时下发
    ctx.need_set_pid = false;

    control_mode_ = ControlAction::kCloseStep;
    HandleControlEvent(checked, ctx);

    SetTargetOpening();
}

// 闭环斜坡
void CalibrationPage::OnPIDRampBtnClicked(bool checked) {
    qDebug() << "OnPIDRampBtnClicked: "<<checked;
    if (IsRampClosing()) {
        // 斜坡缓降未完成，禁止其他操作
        ramp_btn_->setChecked(false);
        return;
    }
    if (checked && sawtooth_wave_btn_ && sawtooth_wave_btn_->isChecked()) {
        sawtooth_wave_btn_->setChecked(false);
        emit SendStopReadNMTCmd();
        StopLoopCycle();
    }
    if (checked && step_btn_->isChecked()) {
        step_btn_->setChecked(false);
        OnPIDStepBtnClicked(false);
    }

    if (!checked) {
        // 取消闭环斜坡：接着周期下发0%目标（斜坡模式），位移到位后停止
        StopRampResponse(true);
        return;
    }

    control_mode_ = ControlAction::kCloseRamp;
    HandleControlEvent(true, MakeRampContext());
    ramp_response_running_ = true;

    SetTargetOpening();
}

ControlContext CalibrationPage::MakeRampContext() {
    ControlContext ctx;
    ctx.side        = IsOnSideControl1() ? kSideOne : kSideTwo;
    ctx.value       = target_edit_->text().toInt();
    ctx.target_cmd  = (ctx.side == kSideOne) ? SDO_SEND_TARGET_1_VALUE_CMD
                                             : SDO_SEND_TARGET_2_VALUE_CMD;
    ctx.close_cmd   = (ctx.side == kSideOne) ? SDO_STOP_1_CMD : SDO_STOP_2_CMD;
    ctx.factor      = 1;
    ctx.loop_mode   = kClosedLoop;
    // 闭环斜坡不再下发PID修改：PID仅在"保存PID参数"按钮按下时下发
    ctx.need_set_pid = false;
    // 斜率限制型斜坡（缩放比FA FA，斜坡时间），启动时只下发一次
    ctx.rpdo2_cfg_cmd = RampRadioAndTimeCMDConfig(SDO_RPDO2_SLOPE_RAMP_CMD, GetRampRadio(), (double)GetRampTime());
    PrintCmd(GetRPDO2CobId(), ctx.rpdo2_cfg_cmd, "rrrr xxx: ");
    ctx.need_ramp_close = true;
    return ctx;
}

void CalibrationPage::StopRampResponse(bool ramp_close) {
    if (!ramp_response_running_) {
        return;   // 斜坡未在运行，无需停止
    }
    ramp_response_running_ = false;
    auto ctx = MakeRampContext();
    ctx.need_ramp_close = ramp_close;
    HandleControlEvent(false, ctx);
}

// ------------------------------------------------------------------
// 取消闭环斜坡后的缓降：立即下发一帧0%目标（斜坡模式），
// stay_timer_ 周期继续下发；位移到达标定的0%开度后停止发送，
// 剩余机械死区自动回落
// ------------------------------------------------------------------
void CalibrationPage::StartRampClose(LoopSide side, const std::vector<uint8_t>& zero_cmd) {
    ramp_closing_.store(true);
    ramp_close_side_ = side;
    // 重置稳定判定状态
    ramp_close_reached_ = false;
    ramp_close_stable_cnt_ = 0;
    ramp_close_last_pos_ = -1.0;
    if (side == kSideOne) {
        cur_fa_val_1_cmd_ = zero_cmd;
    } else if (side == kSideTwo) {
        cur_fa_val_2_cmd_ = zero_cmd;
    }
    // 立即下发一帧，后续由stay_timer_按500ms周期保活
    CAN_MGR_PUSH_CMD(GetRPDOCobId(), zero_cmd);

    SetRampClosingUI(true);
    ramp_close_start_ms_ = QDateTime::currentMSecsSinceEpoch();
    ramp_close_timer_->start();
}

void CalibrationPage::FinishRampClose() {
    ramp_close_timer_->stop();
    CloseTimer(ramp_close_side_);
    CanManager::GetInstance()->ClearCommands();
    emit SendStopReadNMTCmd();
    StopDrawThread();
    SetRampClosingUI(false);
    ramp_close_side_ = kSideNone;
    ramp_closing_.store(false);
}


void CalibrationPage::OnRampCloseCheck() {
    if (!ramp_closing_.load()) {
        ramp_close_timer_->stop();
        return;
    }

    // 0%开度标定的位移值：1侧0%为第5行(row 4)，2侧0%为第7行(row 6)，取位移标定值
    const int zero_row = (ramp_close_side_ == kSideTwo) ? 6 : 4;
    int calib_zero = 0;
    if (displace_table_ && displace_table_->item(zero_row, 2)) {
        calib_zero = displace_table_->item(zero_row, 2)->text().toInt();
    }

    double raw_pos = 0.0;
    bool valid = false;
    {
        std::lock_guard<std::mutex> lk(tpdo_mtx_);
        valid = tpdo_2_info_.valid;
        raw_pos = tpdo_2_info_.posMm;   // 用 double 保留小数，稳定判定需要精度
    }

    bool reached = false;
    if (valid) {
        if (ramp_close_side_ == kSideTwo) {
            // 2侧：开度越大位移越小，回0%时位移增大
            reached = (raw_pos >= calib_zero - kZeroPosTolerance);
        } else {
            // 1侧：开度越大位移越大，回0%时位移减小
            reached = (raw_pos <= calib_zero + kZeroPosTolerance);
        }
        ramp_check_min_ = raw_pos < ramp_check_min_ ? raw_pos : ramp_check_min_;
    }

    // 位移稳定判定：与上次轮询的变化 < 阈值视为"不变"，连续 kStableNeeded 次才算静止。
    // 用于到达0%后确认阀芯已停、最后一包数据已收到，避免提前结束。
    const bool pos_stable = valid && ramp_close_last_pos_ >= 0.0 &&
                            std::abs(raw_pos - ramp_close_last_pos_) < kStablePosTol;
    ramp_close_last_pos_ = raw_pos;
    if (pos_stable) ++ramp_close_stable_cnt_;
    else            ramp_close_stable_cnt_ = 0;
    if (reached) ramp_close_reached_ = true;

    const bool timeout =
        (QDateTime::currentMSecsSinceEpoch() - ramp_close_start_ms_) >= GetRampTime();
    // 停止条件：已到达0%误差范围 且 位移连续稳定不变；或超时兜底
    if ((ramp_close_reached_ && ramp_close_stable_cnt_ >= kStableNeeded) || timeout) {
        if (timeout && !ramp_close_reached_) {
            qDebug() << "RampClose: wait 0% position timeout, force stop";
        }
        FinishRampClose();
        ramp_check_min_ = 10000000;
        ramp_close_reached_ = false;
        ramp_close_stable_cnt_ = 0;
        ramp_close_last_pos_ = -1.0;
    }
}

void CalibrationPage::SetRampClosingUI(bool closing) {
    const bool enabled = !closing;
    for (auto btn : {control_1_btn_, control_2_btn_, control_cur_1_btn_,
                     control_cur_2_btn_, cycle_btn_, side_btn_,
                     step_btn_, ramp_btn_, motion_btn_, save_pid_btn_,
                     sawtooth_wave_btn_}) {
        if (btn) btn->setEnabled(enabled);
    }
    if (displace_table_) {
        displace_table_->setEnabled(enabled);
    }
}

void CalibrationPage::OnPIDMotionBtnClicked(bool checked) {
    if (IsRampClosing()) {
        motion_btn_->setChecked(false);
        return;
    }
    if (checked && sawtooth_wave_btn_ && sawtooth_wave_btn_->isChecked()) {
        sawtooth_wave_btn_->setChecked(false);
        emit SendStopReadNMTCmd();
        StopLoopCycle();
    }
    cur_loop_mode_ = kClosedLoop;
    std::cout << "close cycle clicked, checked:" << checked << std::endl;
    if (!checked) {
        // CAN_MGR_PUSH_CMD(NMT_COB_ID, NMT_CLOSE_READ_CMD);
        emit SendStopReadNMTCmd();
        StopLoopCycle();
        return;
    }
    // 往复运动不再下发PID修改：PID仅在"保存PID参数"按钮按下时下发
    auto ramp_time_cmd = RampRadioAndTimeCMDConfig(SDO_RPDO2_RAMP_TIME_CMD, GetRampRadio(), 5000);
    CAN_MGR_PUSH_CMD(GetRPDO2CobId(), ramp_time_cmd);
    
    control_mode_ = ControlAction::kMotionActive;
    SetTargetOpening();
    StartLoopCycle();
}

void CalibrationPage::SetRampRadio(int radio) {
    if(IsOnSideControl1()) {
        ramp_radio_1_ = (double)radio;
    } else {
        ramp_radio_2_ = (double)radio;
    }
}

double CalibrationPage::GetRampRadio() {
    return IsOnSideControl1() ? ramp_radio_1_ : ramp_radio_2_;
}

int CalibrationPage::GetRampTime() const {
    return ramp_edit_->text().toInt();
}

void CalibrationPage::OnPIDSaveBtnClicked() {
    SetPIDParam();
    QString p_sub_idx = IsOnSideControl1() ? "0x02" : "0x06";
    QString i_sub_idx = IsOnSideControl1() ? "0x03" : "0x07";
    QString d_sub_idx = IsOnSideControl1() ? "0x04" : "0x08";

    QString p_v = QString::number(static_cast<int>(p_edit_->text().toDouble() * 1000));
    QString i_v = QString::number(static_cast<int>(i_edit_->text().toDouble() * 1000));
    QString d_v = QString::number(static_cast<int>(d_edit_->text().toDouble() * 1000));

    emit SendRowValue(p_v, "0x2020", p_sub_idx);
    emit SendRowValue(i_v, "0x2020", i_sub_idx);
    emit SendRowValue(d_v, "0x2020", d_sub_idx);
}

// Implementation for creating displacement area
QWidget* CalibrationPage::CreateDisplacementArea() {
    displacement_group_ = new QGroupBox("位移流量标定区", this);
    displacement_group_->setObjectName("DisplacGroup");

    auto main_layout = new QVBoxLayout(displacement_group_);

    displace_table_ = new QTableWidget(11, 5, this);
    displace_table_->setObjectName("DisplaceTable");
    // displace_table_->setSelectionBehavior(QAbstractItemView::SelectRows); //SelectRows
    displace_table_->setSelectionMode(QAbstractItemView::NoSelection);
    // save_item->setForeground(QBrush(Qt::green));

    QStringList h_headers = {"100%", "50%", "25%", "10%", "0%", "中位", "0%", "10%", "25%", "50%", "100%"};
    for (int i = 0; i < 11; ++i) {
        // displace_table_->setColumnWidth(i, 90);
        displace_table_->setRowHeight(i, 40);

        //位移标定值（初始为标称目标值，标定过程中实时记录实际位移）
        auto calib_stay_item = new QTableWidgetItem(QString::number(GetCalibratYuGuValue(i)));
        calib_stay_item->setTextAlignment(Qt::AlignCenter);
        displace_table_->setItem(i, 0, calib_stay_item);

        //电流标定值
        auto calib_current_item = new QTableWidgetItem("0");
        calib_current_item->setTextAlignment(Qt::AlignCenter);
        displace_table_->setItem(i, 1, calib_current_item);

        //标定预估值（下发目标值，0~1000，50%对应500）
        auto control_value_item = new QTableWidgetItem(QString::number(GetCalibratYuGuValue(i)));
        control_value_item->setTextAlignment(Qt::AlignCenter);
        displace_table_->setItem(i, 2, control_value_item);

        // 标定 
        auto calibItem = new QTableWidgetItem("开始标定");
        calibItem->setTextAlignment(Qt::AlignCenter);
        displace_table_->setItem(i, 3, calibItem);
        // 验证标定
        auto verifyItem = new QTableWidgetItem("验证标定");
        verifyItem->setTextAlignment(Qt::AlignCenter);
        displace_table_->setItem(i, 4, verifyItem);
    }

    ButtonDelegate *btnDelegate = new ButtonDelegate(this);
    btnDelegate->setButtonColumns({3, 4});    // 第3、4列为按钮列
    displace_table_->setItemDelegateForColumn(3, btnDelegate);
    displace_table_->setItemDelegateForColumn(4, btnDelegate);

    connect(btnDelegate, &ButtonDelegate::buttonClicked,
            this, &CalibrationPage::OnCalibButtonClicked);

    displace_table_->setVerticalHeaderLabels(h_headers);
    displace_table_->setHorizontalHeaderLabels({"位移标定值", "电流标定值", "标定预估值", "标定", "验证"});

    info_label_ = new QLabel("当前标定：");

    auto sub_layout = new QHBoxLayout();
    auto displace_target_label = new QLabel("目标值:");
    displace_target_edit_ = new QLineEdit();
    displace_target_edit_->setAlignment(Qt::AlignCenter);
    auto actual_value_label = new QLabel("位移实际值:");
    actual_value_edit_ = new QLineEdit();
    actual_value_edit_->setAlignment(Qt::AlignCenter);
    actual_value_edit_->setReadOnly(true);
    auto real_flow_label = new QLabel("实时流量:");
    auto real_flow_edit = new QLineEdit();
    real_flow_edit->setAlignment(Qt::AlignCenter);
    auto target_flow_label = new QLabel("目标流量:");
    target_flow_edit_ = new QLineEdit();
    target_flow_edit_->setAlignment(Qt::AlignCenter);

    auto save_btn = new QPushButton("保存标定值");
    save_btn->setObjectName("StateBtn");
    save_btn->setFixedHeight(30);
    save_btn->setMinimumWidth(100);

    sub_layout->addWidget(displace_target_label);
    sub_layout->addWidget(displace_target_edit_);
    sub_layout->addStretch();
    sub_layout->addWidget(actual_value_label);
    sub_layout->addWidget(actual_value_edit_);
    sub_layout->addStretch();
    sub_layout->addWidget(real_flow_label);
    sub_layout->addWidget(real_flow_edit);
    sub_layout->addStretch();
    sub_layout->addWidget(target_flow_label);
    sub_layout->addWidget(target_flow_edit_);
    sub_layout->addStretch();
#if 0
    sub_layout->addWidget(state_btn, Qt::AlignRight);
#endif
    sub_layout->addWidget(save_btn, Qt::AlignRight);

    main_layout->addWidget(info_label_, 0, Qt::AlignRight);    
    main_layout->addWidget(displace_table_, 1);
    main_layout->addStretch();
    main_layout->addLayout(sub_layout);

    range_slider_ = new QRangeSlider(this);
    range_slider_->SetRange(0, 1250);   // 目标值刻度0~1250，1250对应125%，加/减1步进1
    main_layout->addWidget(range_slider_);

    connect(range_slider_, &QRangeSlider::valueChanged, [=](int value){
        if(!on_calibrat_) {
            return;
        }

        displace_target_edit_->setText(QString::number(value));
        if(select_calib_ != 5) {
            auto selected_calib_item = displace_table_->item(select_calib_, 0);
            selected_calib_item->setText(QString::number(value));
        }
        // 闭环标定：直接下发0~1000目标值（模式0x21/0x22），滑块/加号动1对应目标值动1
        if(select_calib_ < 6) {
            cur_fa_val_1_cmd_ = SetTargetCMDValue(SDO_CALIB_TARGET_1_VALUE_CMD, value, 1);
        }else {
            cur_fa_val_2_cmd_ = SetTargetCMDValue(SDO_CALIB_TARGET_2_VALUE_CMD, value, 1);
        }
        // PrintCmd(GetRPDOCobId(), cur_fa_val_1_cmd_);
        UpdateCalibInfo();
    });
    connect(displace_table_, &QTableWidget::cellClicked, [this](int row, int col){
        select_calib_ = row;
        if(!on_calibrat_) return;
        // auto control_item = displace_table_->item(row, 2); 
        range_slider_->setValue(GetCalibratValue(row) * 10);
    });
    connect(save_btn, &QPushButton::clicked , this, CalibrationPage::OnSaveCalibValueBtnCLicked);

    connect(this, &CalibrationPage::SendCalibCurrentValue, this, [this](int value){
        if(!on_calibrat_) return;
        auto control_item = displace_table_->item(select_calib_, 1);
        control_item->setText(QString::number(value));
        UpdateCalibInfo();
    });

    return displacement_group_;
}

void CalibrationPage::OnCalibButtonClicked(int row, int column) {
    if (IsRampClosing()) {
        return;   // 斜坡缓降未完成，禁止其他操作
    }
    if (column == 3) {   // 标定列
        // 原 lambda 逻辑，但将 calib_btn 操作替换为表格项操作
        select_calib_ = row;
        InitCalibState(row);   // 改为行索引

        // 获取当前标定状态（通过表格项文本判断）
        QTableWidgetItem *item = displace_table_->item(row, 3);
        bool isCalibrating = (item->text() == "结束标定");

        if (!isCalibrating) {
            // 开始标定
            control_mode_ = ControlAction::kCalib;
            item->setText("结束标定");
            calib_state_ = kStart;
            on_calibrat_ = true;
            // ... 原有开始标定逻辑
            InitCalibValues(row);
            target_flow_edit_->setText(QString::number(GetTargetFlow(row)));
            // 闭环标定流程：先配置PID参数，再下发RPDO2斜坡类型（不带斜坡时间），
            // 然后周期下发RPDO1目标值（模式0x21/0x22，目标值跟随滑块改变）
            CAN_MGR_PUSH_CMD(NMT_COB_ID, NMT_READ_VALUE_CMD);
            if(row != 5) {
                SetPIDParamForSide(row < 6);
                CAN_MGR_PUSH_CMD(GetRPDO2CobId(), SDO_RPDO2_RAMP_TYPE_CMD);
                int value = GetCalibratValue(row) * 10;   // 50%对应500
                if (row < 6) {
                    cur_fa_val_1_cmd_ = SetTargetCMDValue(SDO_CALIB_TARGET_1_VALUE_CMD, value, 1);
                } else {
                    cur_fa_val_2_cmd_ = SetTargetCMDValue(SDO_CALIB_TARGET_2_VALUE_CMD, value, 1);
                }
                LoopSide side = row < 6 ? kSideOne : kSideTwo;
                OpenTimer(side);                
            } else {
                InvalidateTpdoInfo();
                curr_side_ = kSideOne;
            }
            StartDrawThread();
        } else {
            // 结束标定
            StopCalib();
        }
        // 更新高亮（选中前三列）
        for (int c = 0; c < 3; ++c) {
            QTableWidgetItem *it = displace_table_->item(row, c);
            if (it) it->setSelected(on_calibrat_);
        }
        UpdateCalibInfo();  // 需修改此函数以适应新状态

    } else if (column == 4) {  // 验证列
        // 验证按钮逻辑
        if(calib_row_value_.find(row) == calib_row_value_.end()) {
            // 如果该行没有标定值，提示用户先标定
            QMessageBox::warning(this, "提示", "请先进行标定，再进行验证！");
            return;
        }
        QTableWidgetItem *item = displace_table_->item(row, 4);
        // 判断当前是否正在验证（通过文本或额外标志，此处用文本）
        bool isVerifying = (item->text() == "验证中");  // 可自行定义
        if (!isVerifying) {
            control_mode_ = ControlAction::kConfirmCalib;
            item->setText("验证中");
            // 执行启动验证代码（原 checked==true 分支）
            // 闭环验证：下发标定预估值作为RPDO1目标值（模式0x21/0x22）
            // TODO: 发上次标定的结束值
            int target_v = calib_row_value_[row];
            // int target_v = displace_table_->item(row, 2)->text().toInt();
            CAN_MGR_PUSH_CMD(NMT_COB_ID, NMT_READ_VALUE_CMD);
            SetPIDParamForSide(row < 6);
            CAN_MGR_PUSH_CMD(GetRPDO2CobId(), SDO_RPDO2_RAMP_TYPE_CMD);
            if (row < 6) {
                cur_fa_val_1_cmd_ = SetTargetCMDValue(SDO_CALIB_TARGET_1_VALUE_CMD, target_v, 1);
            } else {
                cur_fa_val_2_cmd_ = SetTargetCMDValue(SDO_CALIB_TARGET_2_VALUE_CMD, target_v, 1);
            }
            LoopSide side = row < 6 ? kSideOne : kSideTwo;
            OpenTimer(side);
            StartDrawThread();
            // 将其他验证按钮置为“验证标定”
            for (int r = 0; r < displace_table_->rowCount(); ++r) {
                if (r != row) {
                    auto otherItem = displace_table_->item(r, 4);
                    if (otherItem && otherItem->text() == "验证中")
                        otherItem->setText("验证标定");
                }
            }
        } else {
            // 停止验证
            StopCalib();
        }
    }
}

void CalibrationPage::StopCalib() {
    int row = select_calib_;
    int col = control_mode_ == ControlAction::kCalib ? 3 : 4;
    auto item = displace_table_->item(row, col);
    if (col == 3) {
        item->setText("开始标定");
        calib_state_ = kEnd;
        on_calibrat_ = false;
        SetRowCalib(row, false);
        if (!already_on_calib_) {
            if (row < 6) {
                CAN_MGR_PUSH_CMD(GetRPDOCobId(), SDO_WRITE_CLOSE_1_CMD);
            } else {
                CAN_MGR_PUSH_CMD(GetRPDOCobId(), SDO_WRITE_CLOSE_2_CMD);
            }
        }
        calib_row_value_[row] = range_slider_->value();
    } else if(col == 4) {
        item->setText("验证标定");
        if (row < 6) {
            CAN_MGR_PUSH_CMD(GetRPDOCobId(), SDO_WRITE_CLOSE_1_CMD);
        } else {
            CAN_MGR_PUSH_CMD(GetRPDOCobId(), SDO_WRITE_CLOSE_2_CMD);
        }
    }
    control_mode_ = ControlAction::kActNone;
    LoopSide side = row < 6 ? kSideOne : kSideTwo;
    StopDrawThread();
    CloseTimer(side);
    emit SendStopReadNMTCmd();
}

void CalibrationPage::UpdateCalibInfo() {
    auto side = select_calib_ < 6 ? "1侧" : "2侧";
    side = select_calib_ == 5 ? "中位" : side;
    auto v_head = displace_table_->verticalHeaderItem(select_calib_)->text();
    auto calib_item = displace_table_->item(select_calib_, 0);
    auto control_item = displace_table_->item(select_calib_, 2);
    QString state_str = on_calibrat_? "标定中" : "结束";
    auto text = QString("当前标定：%1 | %2 | %3 | %4 | %5").arg(side).arg(v_head).arg(calib_item->text()).arg(control_item->text()).arg(state_str);
    info_label_->setText(text);
}

void CalibrationPage::OnSaveCalibValueBtnCLicked() {
    if (IsRampClosing()) {
        return;   // 斜坡缓降未完成，禁止其他操作
    }
    if(on_calibrat_ && draw_curve_running_.load()) {
        StopDrawThread();
    }
    for (int r = 0; r < displace_table_->rowCount(); ++r) {
        auto item = displace_table_->item(r, 3);
        if (item) {
            item->setText("开始标定");
            // 取消选中
            item->setSelected(false);
        }
        // 同时清除验证按钮状态
        auto vItem = displace_table_->item(r, 4);
        if (vItem) vItem->setText("验证标定");
        // 取消高亮前三列
        for (int c = 0; c < 3; ++c) {
            auto it = displace_table_->item(r, c);
            if (it) it->setSelected(false);
        }
        SetRowCalib(r, false);
    }
    control_mode_ = ControlAction::kActNone;
    on_calibrat_ = false;
    calib_state_ = kEnd;
    for(int i = 0; i < displace_table_->rowCount(); i++) {
        SetRowCalib(i, false);
        for(int c = 0; c < 3; c++) {
            QTableWidgetItem* item = displace_table_->item(i, c);
            if(item) item->setSelected(false);
        }
        QTableWidgetItem* yugu_item = displace_table_->item(i, 2);
        auto sub_index = QString("0x%1").arg(GetYuGuValueSubIdx(i),2,16,QLatin1Char('0')).toUpper();
        emit SendRowValue(yugu_item->text(), "0x2003", sub_index);

        QTableWidgetItem* curr_item = displace_table_->item(i, 1);
        sub_index = QString("0x%1").arg(GetCurrValueSubIdx(i),2,16,QLatin1Char('0')).toUpper();
        emit SendRowValue(curr_item->text(), "0x2003", sub_index);        
    }
}

void CalibrationPage::InitCalibState(int row) {
   int not_on_end = 0;
    for (int r = 0; r < displace_table_->rowCount(); ++r) {
        if (r == row) continue;
        QTableWidgetItem *item = displace_table_->item(r, 3);
        if (item && item->text() != "开始标定") {
            not_on_end++;
        }
        // 将其他行的标定按钮文本重置为"开始标定"（并清除选中状态）
        if (item) {
            item->setText("开始标定");
        }
        // 同时取消高亮
        for (int c = 0; c < 3; ++c) {
            QTableWidgetItem *it = displace_table_->item(r, c);
            if (it) it->setSelected(false);
        }
        SetRowCalib(r, false);
    }
    already_on_calib_ = (not_on_end > 0);
}


void CalibrationPage::InitCalibValues(int row) {
    if(row < 0 || row > displace_table_->rowCount() - 1) {
        return;
    }
    for(int i = 0; i < displace_table_->rowCount(); i++) {
        auto control_item = displace_table_->item(i, 2); 
        if(i == row) {
            // auto value = control_item->text().toInt();
            auto value = GetCalibratValue(row) * 10;
            range_slider_->setValue(value);
            displace_target_edit_->setText(QString::number(value));
        }
        SetRowCalib(i, i == row);
        for(int c = 0; c < 3; c++) {
            QTableWidgetItem* item = displace_table_->item(i, c);
            if(item) item->setSelected(i == row);
        }
    }
}

void CalibrationPage::SetRowCalib(int row, bool calib) {
    if(row < 0 || row > displace_table_->rowCount() - 1) {
        return;
    }
    auto calib_item = displace_table_->item(row, 0);
    auto control_item = displace_table_->item(row, 2);
    QColor backgd_color = calib ? Qt::blue : Qt::transparent; 
    QColor foregd_color = calib ? Qt::white : Qt::black; 
    calib_item->setBackground(QBrush(backgd_color));
    calib_item->setForeground(QBrush(foregd_color));
    control_item->setBackground(QBrush(backgd_color));
    control_item->setForeground(QBrush(foregd_color));
}

// Implementation for creating signal response area
QWidget* CalibrationPage::CreateSignalResponseArea() {
    signal_group_ = new QGroupBox("周期信号响应区", this);
    signal_group_->setObjectName("SignalGroup");

    auto main_layout = new QVBoxLayout(signal_group_);

    auto cycle_count_label = new QLabel("循环次数");
    auto target_value_label = new QLabel("目标值");
    auto up_time_label = new QLabel("斜坡时间(ms)");
    auto down_time_label = new QLabel("工作位停留时间(ms)");
    auto stop_time_label = new QLabel("中位停留时间(ms)");

    cycle_signal_count_edit_ = new QLineEdit("5");
    cycle_signal_count_edit_->setAlignment(Qt::AlignCenter);
    signal_target_value_edit_ = new QLineEdit("100");
    signal_target_value_edit_->setAlignment(Qt::AlignCenter);
    up_time_edit_ = new QLineEdit("1000");
    up_time_edit_->setAlignment(Qt::AlignCenter);
    down_time_edit_ = new QLineEdit("1000");
    down_time_edit_->setAlignment(Qt::AlignCenter);
    stop_time_edit_ = new QLineEdit("500");
    stop_time_edit_->setAlignment(Qt::AlignCenter);

    auto mode_select_label = new QLabel("模式选择:");
    mode_select_combo_ = new QComboBox();
    mode_select_combo_->setFixedHeight(30);
    // mode_select_combo_->setMinimumWidth(300);
    mode_select_combo_->addItems({"1侧曲线运动", "2侧曲线运动", "双侧曲线运动"});

    auto grid_layout = new QGridLayout();

    grid_layout->addWidget(cycle_count_label, 0, 0, Qt::AlignCenter);
    grid_layout->addWidget(target_value_label, 0, 1, Qt::AlignCenter);
    grid_layout->addWidget(up_time_label, 0, 2, Qt::AlignCenter);
    grid_layout->addWidget(down_time_label, 0, 3, Qt::AlignCenter);
    grid_layout->addWidget(stop_time_label, 0, 4, Qt::AlignCenter);
    grid_layout->addWidget(cycle_signal_count_edit_, 1, 0, Qt::AlignCenter);
    grid_layout->addWidget(signal_target_value_edit_, 1, 1, Qt::AlignCenter);
    grid_layout->addWidget(up_time_edit_, 1, 2, Qt::AlignCenter);
    grid_layout->addWidget(down_time_edit_, 1, 3, Qt::AlignCenter);
    grid_layout->addWidget(stop_time_edit_, 1, 4, Qt::AlignCenter);
    // grid_layout->addWidget(mode_select_label, 2, 0, Qt::AlignCenter);

    auto button_layout = new QHBoxLayout();
    auto sine_wave_btn = new QPushButton("正弦波");
    sine_wave_btn->setMinimumWidth(150);
    sine_wave_btn->setObjectName("WaveBtn");
    sine_wave_btn->setFixedHeight(30);
    sine_wave_btn->setEnabled(false);
    auto sawtooth_wave_btn = new QPushButton("锯齿波");
    sawtooth_wave_btn->setMinimumWidth(150);
    sawtooth_wave_btn->setObjectName("WaveBtn");
    sawtooth_wave_btn->setFixedHeight(30);
    sawtooth_wave_btn->setCheckable(true);
    sawtooth_wave_btn_ = sawtooth_wave_btn;

    button_layout->addWidget(mode_select_label);
    button_layout->addWidget(mode_select_combo_);
    button_layout->addStretch();
    button_layout->addWidget(sine_wave_btn);
    button_layout->addWidget(sawtooth_wave_btn);

    main_layout->addLayout(grid_layout);
    main_layout->addLayout(button_layout);

    connect(sine_wave_btn, &QPushButton::clicked, this, &CalibrationPage::OnSineWaveBtnClicked);
    connect(sawtooth_wave_btn, &QPushButton::clicked, this, &CalibrationPage::OnSawtoothWaveBtnClicked);
    connect(mode_select_combo_, &QComboBox::currentTextChanged, this, [=](const QString &text){
        sine_wave_btn->setEnabled(text == "双侧曲线运动");
    });

    return signal_group_;
}

void CalibrationPage::OnSineWaveBtnClicked() {
    // Implementation for sine wave button click
}

void CalibrationPage::OnSawtoothWaveBtnClicked(bool checked) {
    qDebug() << "OnSawtoothWaveBtnClicked: " << checked;
    if (IsRampClosing()) {
        // 斜坡缓降未完成，禁止其他操作
        sawtooth_wave_btn_->setChecked(false);
        return;
    }
    cur_loop_mode_ = kClosedLoop;
    if (!checked) {
        // 停止：仿照往复运动停止
        emit SendStopReadNMTCmd();
        StopLoopCycle();
        return;
    }

    // 与 PID 调试区按钮互斥：启动锯齿波时取消阶跃/斜坡/往复
    if (step_btn_->isChecked()) { step_btn_->setChecked(false); OnPIDStepBtnClicked(false); }
    if (ramp_btn_->isChecked()) { ramp_btn_->setChecked(false); StopRampResponse(false); }
    if (motion_btn_->isChecked()) { motion_btn_->setChecked(false); emit SendStopReadNMTCmd(); StopLoopCycle(); }

    // 仿照闭环斜坡响应：配置 RPDO2 斜率限制型斜坡，斜坡时间取信号区 up_time_edit_
    const int ramp_ms = qBound(0, up_time_edit_->text().toInt(), kMaxStayTimeMs);
    auto ramp_cfg = RampRadioAndTimeCMDConfig(SDO_RPDO2_SLOPE_RAMP_CMD, GetRampRadio(), (double)ramp_ms);
    CAN_MGR_PUSH_CMD(GetRPDO2CobId(), ramp_cfg);

    control_mode_ = ControlAction::kSawtooth;
    SetTargetOpening();
    StartLoopCycle();
}

// ------------------------------------------------------------------
// 锯齿波周期执行：按"循环次数/目标值/斜坡时间/工作位停留/中位停留"
// 在 0% 与目标值之间往复斜坡。一个周期 = 上升(ramp)+工作位停留 +
// 下降(ramp)+中位停留。模式选择决定执行侧(1侧/2侧/双侧)。
// ------------------------------------------------------------------
void CalibrationPage::ExecuteSawtoothCycle() {
    // 读取参数（钳到合法范围）
    const int cycle_count   = qBound(1, cycle_signal_count_edit_->text().toInt(), 1000);
    const int target_percent= qBound(0, signal_target_value_edit_->text().toInt(), kMaxStayTimeMs);
    const int ramp_ms       = qBound(0, up_time_edit_->text().toInt(), kMaxStayTimeMs);
    const int work_stay     = qBound(0, down_time_edit_->text().toInt(), kMaxStayTimeMs);
    const int neutral_stay  = qBound(0, stop_time_edit_->text().toInt(), kMaxStayTimeMs);
    // 模式选择：1侧 / 2侧 / 双侧
    const QString mode_text = mode_select_combo_ ? mode_select_combo_->currentText() : "1侧曲线运动";
    const bool do_side1 = (mode_text != "2侧曲线运动");
    const bool do_side2 = (mode_text != "1侧曲线运动");

    // 斜坡配置（启动时下发一次）
    auto ramp_cfg = RampRadioAndTimeCMDConfig(SDO_RPDO2_SLOPE_RAMP_CMD, GetRampRadio(), (double)ramp_ms);
    CAN_MGR_PUSH_CMD(GetRPDO2CobId(), ramp_cfg);

    CAN_MGR_PUSH_CMD(NMT_COB_ID, NMT_READ_VALUE_CMD);
    WaitCommandsDrained();
    if (!draw_curve_running_.load()) {
        StartDrawThread();
    }

    int loop_count = 0;
    while (is_open_running_.load() && loop_count < cycle_count) {
        if (stop_requested_.load()) break;

        if (do_side1) {
            if (!RunSawtoothSide(kSideOne, target_percent, ramp_ms, work_stay, neutral_stay)) break;
        }
        if (stop_requested_.load()) break;
        if (do_side2) {
            if (!RunSawtoothSide(kSideTwo, target_percent, ramp_ms, work_stay, neutral_stay)) break;
        }
        ++loop_count;
        qDebug() << "-------锯齿波一个循环结束-------";
    }

    if (is_open_running_.load()) {
        emit SendOpenLoopFinished();
    }
}

static const QStringList y_axis_labels = {"阀芯实时位移", "位移闭环控制偏差", "最终需求值", "PWM输出占空比", "电磁铁实际电流", "电磁铁目标电流"};
static const QMap<QString, AxisUnit> axis_label_unit_map = {
    {"阀芯实时位移", AxisUnit::kmm},
    {"位移闭环控制偏差", AxisUnit::kmm},
    {"最终需求值", AxisUnit::kmm},
    {"PWM输出占空比", AxisUnit::kp},
    {"电磁铁实际电流", AxisUnit::kmA},
    {"电磁铁目标电流", AxisUnit::kmA},
};

    QString name;
    int side;
    QPen pen;
    bool useRightY;
    bool visible;
    WaveCurveType type;
    QVector<WaveDataPoint> points;
static const std::vector<WaveCurve> wave_curves = {
    // ========== 左侧Y轴 useRightY = false ==========
    //          name            side    pen           right_y visible           type              points
    WaveCurve{"阀1PWM输出占空比", 1, QPen(Qt::blue,2),  false, true,  WaveCurveType::kPWMRatio,      {}}, // 默认可见
    WaveCurve{"阀1目标电流",     1, QPen(Qt::blue,2),  false, false, WaveCurveType::kTargetCurrent, {}},
    WaveCurve{"阀1实际电流",     1, QPen(Qt::blue,2),  false, false, WaveCurveType::kRealCurrent,   {}},
    WaveCurve{"阀1实时位移",     1, QPen(Qt::blue,2),  false, false, WaveCurveType::kRealDisp,      {}},
    WaveCurve{"阀1闭环控制偏差", 1, QPen(Qt::blue,2),  false, false, WaveCurveType::kCloseLoopErr,  {}},
    WaveCurve{"阀1最终需求值",   1, QPen(Qt::blue,2),  false, false, WaveCurveType::kDemandVal,     {}},

    WaveCurve{"阀2PWM输出占空比", 2, QPen(Qt::black,2), false, true,  WaveCurveType::kPWMRatio,      {}}, // 默认可见
    WaveCurve{"阀2目标电流",     2, QPen(Qt::black,2), false, false, WaveCurveType::kTargetCurrent, {}},
    WaveCurve{"阀2实际电流",     2, QPen(Qt::black,2), false, false, WaveCurveType::kRealCurrent,   {}},
    WaveCurve{"阀2实时位移",     2, QPen(Qt::black,2), false, false, WaveCurveType::kRealDisp,      {}},
    WaveCurve{"阀2闭环控制偏差", 2, QPen(Qt::black,2), false, false, WaveCurveType::kCloseLoopErr,  {}},
    WaveCurve{"阀2最终需求值",   2, QPen(Qt::black,2), false, false, WaveCurveType::kDemandVal,     {}},
    // 全局唯一的开度曲线：1侧存正值(中线上方)、2侧存负值(中线下方)，见 DrawStay
    WaveCurve{"开度",            1, QPen(Qt::blue,2),  false, false, WaveCurveType::kOpening,       {}},

    // ========== 右侧Y轴 useRightY = true ==========
    WaveCurve{"阀1PWM输出占空比", 1, QPen(Qt::red,2),    true, false, WaveCurveType::kPWMRatio,      {}},
    WaveCurve{"阀1目标电流",     1, QPen(Qt::red,2),    true, false, WaveCurveType::kTargetCurrent, {}},
    WaveCurve{"阀1实际电流",     1, QPen(Qt::red,2),    true, false, WaveCurveType::kRealCurrent,   {}},
    WaveCurve{"阀1实时位移",     1, QPen(Qt::red,2),    true, true,  WaveCurveType::kRealDisp,      {}}, // 默认可见
    WaveCurve{"阀1闭环控制偏差", 1, QPen(Qt::red,2),    true, false, WaveCurveType::kCloseLoopErr,  {}},
    WaveCurve{"阀1最终需求值",   1, QPen(Qt::red,2),    true, false, WaveCurveType::kDemandVal,     {}},

    WaveCurve{"阀2PWM输出占空比", 2, QPen(Qt::green,2),  true, false, WaveCurveType::kPWMRatio,      {}},
    WaveCurve{"阀2目标电流",     2, QPen(Qt::green,2),  true, false, WaveCurveType::kTargetCurrent, {}},
    WaveCurve{"阀2实际电流",     2, QPen(Qt::green,2),  true, false, WaveCurveType::kRealCurrent,   {}},
    WaveCurve{"阀2实时位移",     2, QPen(Qt::green,2),  true, true,  WaveCurveType::kRealDisp,      {}}, // 默认可见
    WaveCurve{"阀2闭环控制偏差", 2, QPen(Qt::green,2),  true, false, WaveCurveType::kCloseLoopErr,  {}},
    WaveCurve{"阀2最终需求值",   2, QPen(Qt::green,2),  true, false, WaveCurveType::kDemandVal,     {}}
};


inline AxisUnit GetAxisUnit(const QString &label) {
    if(axis_label_unit_map.contains(label)){
        return axis_label_unit_map[label];
    }
    return AxisUnit::knone;
}

// 各纵轴类型的 Y 轴量程下限（floor）。Y 轴范围 = max(可见数据最大值, floor)，
// floor 只增不减（棘轮），若切换轴类型时不重置，PWM（原始计数0~10000）的
// floor=10000 会残留，把位移/电流等小量程曲线压成贴底的扁线，看起来像没画。
// 故每类轴给一个合适量程，切换时重置；数据超量程时自动向上扩展。
static const QMap<QString, double> axis_label_y_floor_map = {
    {"阀芯实时位移", 170.0},      // 0x6301 全量程 170mm
    {"位移闭环控制偏差", 50.0},   // 闭环偏差通常较小，超范围自动扩展
    {"最终需求值", 170.0},
    {"PWM输出占空比", 10000.0},   // 0x2014 原始计数 0~10000
    {"电磁铁实际电流", 2000.0},   // 典型工作电流 mA，超范围自动扩展
    {"电磁铁目标电流", 2000.0},
};

inline double GetYAxisFloor(const QString &label) {
    return axis_label_y_floor_map.contains(label) ? axis_label_y_floor_map[label] : 100.0;
}

inline WaveCurveType GetWaveCurveType(const QString &label) {
    return static_cast<WaveCurveType>(y_axis_labels.indexOf(label));
}

// Implementation for creating waveform area
QWidget* CalibrationPage::CreateWaveformArea() {
    waveform_group_ = new QGroupBox("特性曲线显示图", this);

    auto main_layout = new QVBoxLayout(waveform_group_);

    auto sub_layout = new QHBoxLayout();
    auto left_agix_label = new QLabel("左轴:");
    auto left_agix_combo = new QComboBox();
    left_agix_combo->addItems(y_axis_labels);
    left_agix_combo->setCurrentIndex(3);
    auto right_agix_label = new QLabel("右轴:");
    auto right_agix_combo = new QComboBox();
    right_agix_combo->addItems(y_axis_labels);
    right_agix_combo->setCurrentIndex(0);
    auto bottom_agix_label = new QLabel("底轴:");
    auto bottom_agix_combo = new QComboBox();
    // X轴选项：时间(s)/时间(ms)/实时位移(mm)/实际电流(mA)。
    // "开度"选项已隐藏（代码能力保留 setXAxisOpening，需要时可直接加回）
    bottom_agix_combo->addItems({"时间(s)", "时间(ms)", "实时位移(mm)", "实际电流(mA)"});

    auto clear_btn = new QPushButton("清除");

    sub_layout->addWidget(left_agix_label);
    sub_layout->addWidget(left_agix_combo);
    sub_layout->addWidget(right_agix_label);
    sub_layout->addWidget(right_agix_combo);
    sub_layout->addWidget(bottom_agix_label);
    sub_layout->addWidget(bottom_agix_combo);
    sub_layout->addStretch();
    sub_layout->addWidget(clear_btn, 0, Qt::AlignRight);

    #ifdef ENABLE_WAVEFORM_DISPLAY
        std::cout << "Creating waveform display widget...";
        // auto waveform_display = new QWidget(); // Placeholder for actual waveform display widget
        QPerfCurve *waveform_display = new QPerfCurve();
        // 初始化曲线
        QVector<double> time = {0};
        QVector<double> displacement = {0};
        QVector<double> flow = {0};

        waveform_display->setTimeData(time);
        waveform_display->addCurve("Displacement", displacement, AxisType::Left);
        waveform_display->addCurve("Flow", flow, AxisType::Right);

        // 设置最大数据点数（保留最近100个点）
        waveform_display->setMaxDataPoints(100);
        
        // 启用自动刷新（每50ms刷新一次）
        waveform_display->setAutoRefreshInterval(50);
        waveform_display->setAutoRefreshEnabled(true);

        waveform_display->resize(800, kCmdTimeOut);
        waveform_display->show();       
        // 模拟动态数据生成
        // QTimer dataTimer;
        double t = 0;
        QObject::connect(&data_timer_, &QTimer::timeout, [&]() {
            t += 0.1;
            double disp = 10 * sin(t) + 5 * sin(0.5 * t);
            double flow = 8 * cos(t * 0.7) + 3 * sin(t * 1.2);
            
            QMap<QString, double> dataPoint;
            dataPoint["Displacement"] = disp;
            dataPoint["Flow"] = flow;
            std::cout << "Appending data point at time:" << t << "Displacement:" << disp << "Flow:" << flow;
            
            waveform_display->appendDataPoint(t, dataPoint);
        });
        // data_timer_.start(100);
#endif

    // MainWindow构造
    m_wavePlot = new QWavePlotWithLegendWidget(this);

    AxisConfig cfg;
    cfg.left_y = "PWM输出占空比";
    cfg.right_y = "阀芯实时位移";
    cfg.bottom_x = "时间";

    cfg.left_y_unit = AxisUnit::kp;
    cfg.right_y_unit = AxisUnit::kmm;
    cfg.bottom_x_unit = AxisUnit::ks;

    m_wavePlot->setupAxis(cfg);
    // m_wavePlot->setAutoY(true);

    for(auto curve : wave_curves) {
        auto index = m_wavePlot->addCurve(curve);
    }

    main_layout->addLayout(sub_layout);
    main_layout->addWidget(m_wavePlot);

    connect(this, &CalibrationPage::SendDrawStayFaInfo, this, CalibrationPage::DrawStay);
    connect(clear_btn, &QPushButton::clicked, [this] (){
        m_wavePlot->clearAll();
        // 不在此处设 m_time_ 为当前时间——否则清除到下次启动绘图之间的空闲间隔
        // 会被 OnDrawStayFa 计入 m_time。改为设标志，等绘图线程真正开始计时首帧再重置
        {
            std::lock_guard<std::mutex> lk(m_time_mtx_);
            m_time_need_reset_ = true;
        }
    });
    connect(left_agix_combo, &QComboBox::currentTextChanged, this, [=](const QString &text){
        m_wavePlot->updateAxis(AxisName::kLeftY, text, GetAxisUnit(text));
        m_wavePlot->showCurveType(false, GetWaveCurveType(text));
        // 切换轴类型时重置 Y 轴量程下限，防止上一类型（如 PWM 的 10000）
        // 残留把小量程曲线压扁
        m_wavePlot->setLeftYMaxFloor(GetYAxisFloor(text));
    });
    connect(right_agix_combo, &QComboBox::currentTextChanged, this, [=](const QString &text){
        m_wavePlot->updateAxis(AxisName::kRightY, text, GetAxisUnit(text));
        m_wavePlot->showCurveType(true, GetWaveCurveType(text));
        m_wavePlot->setRightYMaxFloor(GetYAxisFloor(text));
    });
    // 下拉框构造期 setCurrentIndex 不触发 currentTextChanged，手动补发一次，
    // 让初始轴类型（左PWM/右位移）的曲线可见性与 Y 轴量程下限正确生效
    emit left_agix_combo->currentTextChanged(left_agix_combo->currentText());
    emit right_agix_combo->currentTextChanged(right_agix_combo->currentText());
    connect(bottom_agix_combo, static_cast<void(QComboBox::*)(int)>(&QComboBox::currentIndexChanged), this, [=](int index){
        if (index == 2) {
            // X轴=实时位移：横坐标为各点采样时刻的实时位移(0~170mm)
            m_wavePlot->updateAxis(AxisName::kBottomX, QStringLiteral("实时位移"), AxisUnit::kmm);
            m_wavePlot->setXAxisMode(XAxisMode::kDisp);
        } else if (index == 3) {
            // X轴=实际电流：横坐标为各点采样时刻的实际电流(mA)，视野自适应
            m_wavePlot->updateAxis(AxisName::kBottomX, QStringLiteral("实际电流"), AxisUnit::kmA);
            m_wavePlot->setXAxisMode(XAxisMode::kCurr);
        } else {
            AxisUnit uint = index == 0? AxisUnit::ks : AxisUnit::kms;
            m_wavePlot->updateAxis(AxisName::kBottomX, QString("时间"), uint);
            m_wavePlot->setXAxisMode(XAxisMode::kTime);
        }
    });
    connect(this, &CalibrationPage::SendMarkGapAllCurves, this, [this](){
        m_wavePlot->markGapAllCurves();
    });
    connect(this, &CalibrationPage::SendMarkGapSideCurves, this, [this](int side){
        m_wavePlot->markGapSide(side);
    });
    // 阶段边界标记：worker 线程 emit 时已取好绘图时间（emit 前取，避免主线程
    // 事件排队延迟把标记整体推右），这里只负责落标记
    connect(this, &CalibrationPage::SendPhaseMark, this, [this](QString label, double plot_t){
        if (m_wavePlot) {
            m_wavePlot->appendMarker(plot_t, label);
        }
    });
    return waveform_group_;
}

void CalibrationPage::StartDrawThread() {
    // 开启新数据段：必须在 early return 之前执行——即使绘图线程已在运行
    // （上一个动作未停就启动新动作），也要开新段，否则新旧数据连在一起，
    // 看起来就是接着上一次结束的位移画。旧段数据保留照常显示
    if (m_wavePlot) {
        m_wavePlot->beginNewSession();
    }
    if(draw_curve_thread_ != nullptr){
        return; //已经启动，防止重复创建
    }
    draw_curve_running_.store(true);
    draw_curve_thread_ = QThread::create([this](){
        while(draw_curve_running_.load()) {
            OnDrawStayFa();
            QThread::msleep(kSleepTimeOut);
        }
    });
    draw_curve_thread_->start();
}

void CalibrationPage::StopDrawThread() {
    if(draw_curve_thread_ == nullptr) {
        return;
    }
    // CAN_CLEAR_BUFF
    draw_curve_running_.store(false);//退出循环条件
    draw_curve_thread_->wait();
    delete draw_curve_thread_;
    draw_curve_thread_ = nullptr;

    // 排空残留的 SendDrawStayFaInfo 信号：OnDrawStayFa 在绘图线程里 emit
    // (queued connection 到主线程 DrawStay)，线程退出后已 emit 但未处理的
    // 信号仍在主线程事件队列里。若不先排空，markGapAllCurves 会打在残留帧
    // 之前，残留帧落在 gap 之后成为"gap 后的新点"，与下一轮新点连成线，
    // 看起来就是"从上次结束位置接着画"。排空后再打 gap，确保 gap 落在
    // 上一轮真正最后一帧之后。
    QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents |
                                    QEventLoop::ExcludeSocketNotifiers);

    if (m_wavePlot) {
        m_wavePlot->markGapAllCurves();
    }
}

void CalibrationPage::OnReadTpdo2Position(can_frame frame) {
    int cur_side = static_cast<int>(curr_side_);
    if (curr_side_ == kSideNone) {
        return;
    }
    // B0字节解析：高4位运行模式，低4位阀ID
    uint8_t b0 = frame.data[0];
    int valveId = static_cast<int>(b0 & 0x0F);
    uint8_t runMode = (b0 >> 4) & 0x0F;

    if(valveId != cur_side) {
        return;
    }

    Tpdo2PositionInfo info{};
    info.valid = true;
    info.valveId = valveId;
    info.runMode = runMode;

    // B1: 0x6374 窗口监控状态
    info.windowMonitorStatus = frame.data[1];
    const uint8_t statusByte = info.windowMonitorStatus;
    info.bit0_ReachDelay    = (statusByte & (1 << 0)) != 0;
    info.bit1_InWindow      = (statusByte & (1 << 1)) != 0;
    info.bit2_MonitorEnable = (statusByte & (1 << 2)) != 0;
    info.bit3_WindowErr     = (statusByte & (1 << 3)) != 0;

    // B2‑B3 0x6301 阀芯位置反馈
    info.rawPosition = ExtractFromDataList(frame.data, 2, 3);
    info.posMm = static_cast<double>(info.rawPosition) * 170.0 / 1000.0;

    // B4‑B5 0x6350 闭环控制偏差
    info.ctrlDeviation = ExtractFromDataList(frame.data, 4, 5);
    // 【修正】原来用 rawPosition 算，明显是笔误
    info.deviationMm = static_cast<double>(info.rawPosition) * 170.0 / 1000.0;

    // B6‑B7 0x6310 最终需求值
    info.demandValue = ExtractFromDataList(frame.data, 6, 7);
    // 【修正】同上
    info.demandValueMm = static_cast<double>(info.rawPosition) * 170.0 / 1000.0;

    // 一次性写共享结构体
    {
        std::lock_guard<std::mutex> lk(tpdo_mtx_);
        tpdo_2_info_ = info;
    }

    // std::cout << "\n==== TPDO2(0x2C0) Parse Result ====" << std::endl;
    // std::cout << "valveId      :" << tpdo_2_info_.valveId << std::endl;
    // std::cout << "runMode      :" << (int)tpdo_2_info_.runMode << std::endl;
    // std::cout << "winMonitorSt :" << (int)tpdo_2_info_.windowMonitorStatus << std::endl;
    // std::cout << "rawPosition  :" << tpdo_2_info_.rawPosition << std::endl;
    // std::cout << "pos(mm)      :" << tpdo_2_info_.posMm << std::endl;
    // std::cout << "ctrlDeviation:" << tpdo_2_info_.ctrlDeviation << std::endl;
    // std::cout << "demandValue  :" << tpdo_2_info_.demandValue << std::endl;
    // std::cout << "Bit0到位延时:" << tpdo_2_info_.bit0_ReachDelay << " Bit1窗口内:" << tpdo_2_info_.bit1_InWindow << std::endl;
    // std::cout << "Bit2监控开启:" << tpdo_2_info_.bit2_MonitorEnable << " Bit3窗口异常:" << tpdo_2_info_.bit3_WindowErr << std::endl;
    // std::cout << "====================================\n" << std::endl;
}

// ------------------------------------------------------------------
// 开度计算（往复运动-开度计算笔记）：
// 1. 按当前控制侧确定开度-位移映射点（标定表"位移标定值"列）：
//    1侧 rows0-4  → 开度 {100%, 50%, 25%, 10%, 0%}（开度越大位移越大）
//    2侧 rows6-10 → 开度 {0%, 10%, 25%, 50%, 100%}（开度越大位移越小）
// 2. 找到当前位移所在的相邻开度点区间
// 3. 线性插值：开度 = 区间下限开度
//    + (当前位移-下限位移)/(上限位移-下限位移) × 区间开度跨度
// 端点外限幅取最近开度点的值；表项无效时回退标称预估值
// ------------------------------------------------------------------
double CalibrationPage::ComputeOpening(int side, double raw_pos) const {
    static const double kOpenings1[5] = {100, 50, 25, 10, 0};
    static const double kOpenings2[5] = {0, 10, 25, 50, 100};
    const bool side_two = (side == 2);
    const int base_row = side_two ? 6 : 0;
    const double* openings = side_two ? kOpenings2 : kOpenings1;

    // 读取该侧5个开度点对应的位移标定值
    std::pair<double, double> pts[5];   // {位移, 开度}
    for (int i = 0; i < 5; ++i) {
        double disp = GetCalibratYuGuValue(base_row + i);   // 标称预估值兜底
        auto item = displace_table_ ? displace_table_->item(base_row + i, 0) : nullptr;
        if (item) {
            bool ok = false;
            const double v = item->text().toDouble(&ok);
            if (ok) disp = v;
        }
        pts[i] = {disp, openings[i]};
    }

    // 端点限幅（两侧的位移均按行序递减：row0/row6位移最大）
    if (raw_pos >= pts[0].first) return pts[0].second;
    if (raw_pos <= pts[4].first) return pts[4].second;

    // 区间查找 + 线性插值
    for (int i = 0; i < 4; ++i) {
        const double d0 = pts[i].first,   o0 = pts[i].second;
        const double d1 = pts[i + 1].first, o1 = pts[i + 1].second;
        const bool in_range = (d0 >= d1) ? (raw_pos <= d0 && raw_pos >= d1)
                                         : (raw_pos >= d0 && raw_pos <= d1);
        if (in_range) {
            if (std::abs(d1 - d0) < 1e-9) return o0;
            return o0 + (raw_pos - d0) / (d1 - d0) * (o1 - o0);
        }
    }
    return pts[4].second;
}

// 位移曲线绘制
// 读取绘图时间轴当前值（与 OnDrawStayFa 的 m_time 同源、同锁）
double CalibrationPage::CurrentPlotTime() {
    std::lock_guard<std::mutex> lk(m_time_mtx_);
    // m_time 只在绘图线程每次轮询（300ms）时推进，worker 在两次轮询之间
    // 直接取 m_time 会偏早最多 300ms，导致阶段标记不落在真实发令时刻。
    // 这里用 m_time_（最近一次轮询的墙钟）外推到当前时刻，绘图线程停止时
    // 不外推（m_time_ 会越来越旧，外推会飞掉）。
    if (draw_curve_running_.load(std::memory_order_acquire)) {
        const double dt = static_cast<double>(m_time_.msecsTo(QDateTime::currentDateTime())) / 1000.0;
        if (dt > 0 && dt < 1.0) {
            return m_time + dt;
        }
    }
    return m_time;
}

void CalibrationPage::OnDrawStayFa() {
    DrawCurveInfo info;
    info.side = static_cast<int>(curr_side_);
    // 当前侧位置数据是否有效：切换控制侧后、当前阀首帧 TPDO2 未到前为 false。
    // ON_TEST_MODE 下数据同样来自 TPDO 解析（CanManager 日志回放线程提供真机记录），
    // 因此不再区分模式，统一走下面的解析数据路径
    bool has_pos = false;
    // 先在锁里把数据拷出来，避免长时间持锁
    {
        std::lock_guard<std::mutex> lk(tpdo_mtx_);
        has_pos = tpdo_2_info_.valid;
        if (has_pos) {
            info.pos_mm       = tpdo_2_info_.posMm;
            info.deviation    = tpdo_2_info_.deviationMm;
            info.demand_value = tpdo_2_info_.demandValueMm;
        }
        if(tpdo_3_info_.valid) {
            info.pwm_ratio    = tpdo_3_info_.GetPwmAbs();
            info.real_curr    = tpdo_3_info_.GetActualCurrentAbsMa();
            info.target_curr  = tpdo_3_info_.GetTargetCurrentAbsMa();
        }
    }

    // 时间累计
    {
        std::lock_guard<std::mutex> lk(m_time_mtx_);
        const auto now = QDateTime::currentDateTime();
        // 清除后首帧：以当前时刻为基准，m_time 归零，diss=0 → 第一帧时间戳为 0
        if (m_time_need_reset_) {
            m_time_need_reset_ = false;
            m_time_ = now;
            m_time = 0.0;
        }
        const int diss = m_time_.msecsTo(now);
        m_time += static_cast<double>(diss) / 1000.0;
        info.time = m_time;
        m_time_ = now;
    }

    // 真实模式下当前阀的位置数据无效（刚切换控制侧、上一阀的残留缓存
    // 已失效、新阀首帧未到）：不发帧不画点，时间照常推进，等有效帧
    // 到来再继续画。否则会把残留值/0 画到当前阀的曲线上，看起来就是
    // "从上次的结束位置开始"
    if (!has_pos) {
        return;
    }

    emit SendDrawStayFaInfo(info);
    emit SendCalibCurrentValue(static_cast<int>(info.real_curr));
}

void CalibrationPage::DrawStay(const DrawCurveInfo &info) {
    int control_side = info.side;
    if(control_side != 1 && control_side != 2) {
        return;
    }
    // 先告知绘图组件本帧的开度/实时位移/实际电流，之后追加的数据点会带上
    // 这三个参考值(xref/xrefDisp/xrefCurr)，供 X轴=开度/实时位移/实际电流
    // 模式作横坐标；
    // 同时写入全局唯一的"开度"曲线（1侧存正值、2侧存负值，仅数据记录，
    // 可通过图例勾选查看；注意：导出数据时2侧为负值）
    double opening = ComputeOpening(control_side, info.pos_mm);
    m_wavePlot->setSideRefValues(control_side, opening, info.pos_mm, info.real_curr);
    if (control_side == 2) {
        opening = -opening;
    }
    m_wavePlot->appendDataByType(WaveCurveType::kOpening, info.time, opening);

    m_wavePlot->appendData(control_side, WaveCurveType::kRealDisp, info.time, info.pos_mm);
    m_wavePlot->appendData(control_side, WaveCurveType::kCloseLoopErr, info.time, info.deviation);
    m_wavePlot->appendData(control_side, WaveCurveType::kDemandVal, info.time, info.demand_value);
    m_wavePlot->appendData(control_side, WaveCurveType::kPWMRatio, info.time, info.pwm_ratio);
    m_wavePlot->appendData(control_side, WaveCurveType::kRealCurrent, info.time, info.real_curr);
    m_wavePlot->appendData(control_side, WaveCurveType::kTargetCurrent, info.time, info.target_curr);

    if(on_calibrat_) {
        actual_value_edit_->setText(QString::number(info.pos_mm, 'f', 2));
        // 位移标定值实时记录当前实际位置（0x6301原始刻度0~1000），
        // 取消闭环斜坡时用0%行的该值判断是否到位
        // int raw_pos = 0;
        // {
        //     std::lock_guard<std::mutex> lk(tpdo_mtx_);
        //     raw_pos = tpdo_2_info_.rawPosition;

        // }
        // qDebug() << "curren calibration row:" << select_calib_ << "actual pos:" << info.pos_mm;
        if(select_calib_ == 5){
            auto calib_pos_item = displace_table_->item(select_calib_, 0);
            if(calib_pos_item) {
                calib_pos_item->setText(QString::number((int)info.pos_mm));
            }
        }
    }
}

// 电流
void CalibrationPage::OnReadTpdo3Current(can_frame frame) {
    const int cur_side = static_cast<int>(curr_side_);
    if (curr_side_ == kSideNone) {
        return;
    }

    const int16_t pwmOut = static_cast<int16_t>(ExtractFromDataList(frame.data, 0, 1));
    const int frameValveId = (pwmOut >= 0) ? 1 : 2;

    if (frameValveId != cur_side) {
        return;                       // 静默丢弃
    }

    Tpdo3CurrentInfo info{};
    info.valid = true;
    info.pwmOutput = pwmOut;
    info.actualCurrentMa = static_cast<int16_t>(ExtractFromDataList(frame.data, 2, 3));
    info.targetCurrentMa = static_cast<int16_t>(ExtractFromDataList(frame.data, 4, 5));
    info.reserved        = static_cast<uint16_t>(ExtractFromDataList(frame.data, 6, 7));

    {
        std::lock_guard<std::mutex> lk(tpdo_mtx_);
        tpdo_3_info_ = info;
    }

    // 调试打印，对齐文档示例输出
    // std::cout << "\n==== TPDO3(0x3C0) Parse Result ====" << std::endl;
    // std::cout << "valveId        :" << tpdo_3_info_.GetValveId() << std::endl;
    // std::cout << "PWM Output(raw):" << tpdo_3_info_.pwmOutput << "  | 物理PWM(abs):" << tpdo_3_info_.GetPwmAbs() << std::endl;
    // std::cout << "ActualCurrent(raw mA):" << tpdo_3_info_.actualCurrentMa << " | 物理电流:" << tpdo_3_info_.GetActualCurrentAbsMa() << "mA" << std::endl;
    // std::cout << "TargetCurrent(raw mA):" << tpdo_3_info_.targetCurrentMa << " | 物理电流:" << tpdo_3_info_.GetTargetCurrentAbsMa() << "mA" << std::endl;
    // std::cout << "Reserved       :0x" << std::hex << tpdo_3_info_.reserved << std::dec << std::endl;
    // std::cout << "====================================\n" << std::endl;
}