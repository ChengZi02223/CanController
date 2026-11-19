#ifndef _BASIC_INFO_BAR_H_
#define _BASIC_INFO_BAR_H_

#include "QtWidgets.h"

enum LayoutStyle {
    kHar,
    kVal
};

enum TestState {
    kTestStart,
    kTestEnd
};

enum InfoType {kSerialNum, kModel, kChannelCount, kManufacturer, kVersion, kBaudRate, kProtocol};
struct BasicInfo {
    QString serial_num;     // 序列号
    QString date;           // 日期
    QString model;          // 型号
    QString channel_count;  // 联数
    QString manufacturer;   // 厂家
    QString version;        // 版本
    QString baud_rate;      // 波特率
    QString protocol;       // 协议
};

class BasicInfoBar : public QGroupBox {
    Q_OBJECT
public:
    BasicInfoBar(LayoutStyle style, QWidget* parent = nullptr);
    ~BasicInfoBar(){}
    void SetSerialNum(const QString& serial_num);
    QString GetSerialNum() const;
    void SetDate(const QString& date);
    QString GetDate() const;
    QString GetModel() const;
    QString GetChannelCount() const;
    QString GetManufacturer() const;
    QString GetVersion() const;
    void SetBaudRate(const QString& baud_rate);
    QString GetBaudRate() const;
    QString GetProtocol() const;
    void InitData(BasicInfo info = BasicInfo());
    void SetChannelCountEnabledOnly(bool enabled);

signals:
    void SendTestState(TestState state);
    void SendInfoChanged(InfoType type, QString value);

public slots:
    void OnChangeInfo(InfoType type, QString value);
    void SetModel(const QString& model);
    void SetChannelCount(const QString& channel_count);
    void SetManufacturer(const QString& manufacturer);
    void SetVersion(const QString& version);   
    void SetProtocol(const QString& protocol);     
    void OnStartBtnClicked();

private:
    void InitBar(LayoutStyle style);
    void CreateHarBar();
    void CrateValBar();
    

private:
    QHBoxLayout* main_layout_ = nullptr;
    QInfoEdit* serial_num_edit_ = nullptr;     //序列号
    QInfoEdit* date_edit_ = nullptr;           //日期
    QInfoEdit* model_edit_ = nullptr;          //型号
    QInfoEdit* channel_count_edit_ = nullptr;  //联数
    QInfoEdit* manufacturer_edit_ = nullptr;   //厂家
    QInfoEdit* version_edit_ = nullptr;        //版本
    QInfoEdit* baud_rate_edit_ = nullptr;      //波特率
    QInfoEdit* protocol_edit_ = nullptr;       //协议
    QPushButton* start_btn_ = nullptr;         //测试开始按钮

    TestState state_ = kTestEnd;
};









#endif // _BASIC_INFO_H_