#pragma once
// #include "ui_CanController.h"
#include "QtWidgets.h"

class SettingPage;
class CalibrationPage;

class CanController : public QWidget {
    Q_OBJECT
    
public:
    static CanController* GetInstance(QWidget* parent = nullptr) {
        static CanController instance(parent);
        return &instance;
    }
    void SetChannelCount(const QString& channel_count);
signals:
    void SendCloseControl();
private slots:
    void OnWarningFrame(const QByteArray &data);
    void OnWarningMessage(const QString &msg);
private:
    CanController(QWidget* parent = nullptr);
    ~CanController();
    void InitWindow();
    // 优雅退出：趁 QApplication/事件循环还在时停掉所有后台线程与定时器
    void closeEvent(QCloseEvent* event) override;
    
    void InitData();
    void InitBasicInfo();
    
    void CreateTabButtons();

private:
    QVBoxLayout* main_layout_ = nullptr;
    QStackedWidget* stacked_widget_ = nullptr;
    SettingPage* setting_page_ = nullptr;
    CalibrationPage* calibration_page_ = nullptr;
};