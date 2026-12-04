// Copyright (C) 2020 ~ 2021 Uniontech Software Technology Co.,Ltd.
// SPDX-FileCopyrightText: 2023-2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

extern "C" {
#include "camview.h"
#include "v4l2_formats.h"
}
#include "mainwindow.h"
#include "capplication.h"
#include "cameraconfig.h"
#include "acobjectlist.h"
#include "dbus_adpator.h"
#include "globalutils.h"
#include <datamanager.h>

#ifdef DTKCORE_CLASS_DConfigFile
#include <DConfig>
#endif

extern "C" {
#include <libimagevisualresult/visualresult.h>
}

#include <DMainWindow>
#include <DWidgetUtil>
#include <DLog>
#include <DApplicationSettings>

#include <QSharedMemory>
#include <QTime>
#include <QByteArray>
#include <QVector>

#include <unistd.h>
#include <fcntl.h>
#include <stdio.h>
#include <csignal>
#include <X11/Xlib.h>

#ifndef DEEPIN_CAMERA_PRO
#include "config.h"
#else
#define VERSION ""
#endif

DWIDGET_USE_NAMESPACE

//判断是否采用wayland显示服务器
static bool CheckWayland()
{
    auto e = QProcessEnvironment::systemEnvironment();
    QString XDG_SESSION_TYPE = e.value(QStringLiteral("XDG_SESSION_TYPE"));
    QString WAYLAND_DISPLAY = e.value(QStringLiteral("WAYLAND_DISPLAY"));

    if (XDG_SESSION_TYPE == QLatin1String("wayland") || WAYLAND_DISPLAY.contains(QLatin1String("wayland"), Qt::CaseInsensitive)) {
        return true;
    } else
        return false;
}

static bool CheckFFmpegEnv()
{
    QDir dir;
    QString path = QLibraryInfo::location(QLibraryInfo::LibrariesPath);
    dir.setPath(path);
    QStringList list = dir.entryList(QStringList() << (QString("libavcodec") + "*"), QDir::NoDotAndDotDot | QDir::Files);
    QString libName = nullptr;
    QRegExp re("libavcodec.so.*");   //Sometimes libavcodec.so may not exist, so find it through regular expression.
    for (int i = 0; i < list.count(); i++) {
        if (re.exactMatch(list[i])) {
            libName = list[i];
            break;
        }
    }

    if (libName != nullptr) {
        QLibrary libavcodec;   //检查编码器是否存在
        libavcodec.setFileName(libName);
        qDebug() << "Whether the libavcodec is loaded successfully: " << libavcodec.load();
        typedef AVCodec *(*p_avcodec_find_encoder)(enum AVCodecID id);
        p_avcodec_find_encoder m_avcodec_find_encoder = nullptr;
        m_avcodec_find_encoder = reinterpret_cast<p_avcodec_find_encoder>(libavcodec.resolve("avcodec_find_encoder"));

        AVCodec *pCodec = nullptr;
        if (m_avcodec_find_encoder)
            pCodec = m_avcodec_find_encoder(AV_CODEC_ID_H264);

        if (pCodec) {
            qDebug() << "Video encoder exists. AVCodecID:" << AV_CODEC_ID_H264;
            DataManager::instance()->setEncExists(true);
        } else {
            qWarning() << "Can not find output video encoder! AVCodecID:" << AV_CODEC_ID_H264;
            DataManager::instance()->setEncExists(false);
        }

        return true;
    }
    return false;
}

// 由于DDE在某些情况下会kill掉deepin-camera进程，同时埋点会认为deepin-camera出错，所以这里监听信号，正常退出
// 添加信号处理函数
static void handleSignal(int sig)
{
    qWarning() << "Received signal:" << sig;
    // 在HW机器、SW机器上，发现使用exit(0)退出会导致Qt某些函数空指针异常，从而导致崩溃，疑似在资源回收环节出了问题。所以我们使用QApplication::quit()更优雅地退出。
    QApplication::quit();
    //exit(0);
}

int main(int argc, char *argv[])
{
    // 硬编定制开关：仅卓怡 NL60R 通过 os-config 下发的 DConfig override 将其置为 true。
    // 只有开启时才尝试 VAAPI 硬编并开启 Xlib 线程安全；其余机型行为完全不变。
    bool hwEncodeEnabled = false;
#ifdef DTKCORE_CLASS_DConfigFile
    {
        DConfig *encodeCfg = DConfig::create("org.deepin.camera", "org.deepin.camera.encode");
        if (encodeCfg && encodeCfg->isValid() && encodeCfg->keyList().contains("hwEncodeStatus")) {
            hwEncodeEnabled = encodeCfg->value("hwEncodeStatus").toBool();
        }
    }
#endif
    set_hw_encode_status(hwEncodeEnabled ? 1 : 0);
    if (hwEncodeEnabled) {
        // 编码子线程会经 libva-x11 调用 XOpenDisplay；
        // 必须在任何 Xlib/Qt 使用之前开启 Xlib 线程安全，否则子线程里 XOpenDisplay 返回 NULL。
        XInitThreads();
    }

    // QApplication 尚未创建，提前设置应用标识，保证日志路径可被正确计算
    QCoreApplication::setOrganizationName("deepin");
    QCoreApplication::setApplicationName("deepin-camera");

    // 将日志配置提前，以确保所有日志没有遗漏
    //qputenv("QT_LOGGING_RULES", "*.debug=true;*.info=true");
    DLogManager::registerConsoleAppender();
    DLogManager::registerFileAppender();
    qInfo() << "LogFile:" << DLogManager::getlogFilePath();

    // Task 326583 不参与合成器崩溃重连
    unsetenv("QT_WAYLAND_RECONNECT");

    QAccessible::installFactory(accessibleFactory);
    bool bWayland = CheckWayland();
    bool bFFmpegEnv = CheckFFmpegEnv();
    if (argc > 1) {
        if (QString(argv[1]) == "-g") {
            bFFmpegEnv = false;
            qDebug() << "当前为gstreamer测试环境..";
        }
    }
    DataManager::instance()->setEncodeEnv(bFFmpegEnv ? FFmpeg_Env : GStreamer_Env);
    qWarning() << "EncodeEnv:" << (bFFmpegEnv ? "FFmpeg_Env" : "GStreamer_Env");

    //root login for this application
    if (!QString(qgetenv("XDG_CURRENT_DESKTOP")).toLower().startsWith("deepin")) {
        setenv("XDG_CURRENT_DESKTOP", "Deepin", 1);
    }

    if (bWayland) {
        //默认走xdgv6,该库没有维护了，因此需要添加该代码
        qputenv("QT_WAYLAND_SHELL_INTEGRATION", "kwayland-shell");
        QSurfaceFormat format;
        format.setRenderableType(QSurfaceFormat::OpenGLES);
        format.setDefaultFormat(format);
        set_wayland_status(1);
    }
    int mp4Encode = -1;
#ifdef DTKCORE_CLASS_DConfigFile
    //需要查询是否对X机型设置MP4编码缓存特殊处理
    DConfig *dconfig = DConfig::create("org.deepin.camera", "org.deepin.camera.encode");
    if (dconfig && dconfig->isValid() && dconfig->keyList().contains("mp4EncodeMode")) {
        mp4Encode = dconfig->value("mp4EncodeMode").toInt();
        set_pugx_status(mp4Encode);
    }

    int forceGles = -1;
    if (dconfig && dconfig->isValid() && dconfig->keyList().contains("forceGles")) {
        forceGles = dconfig->value("forceGles").toInt();
        set_forceGles(forceGles);
    }

    QString projectId = "";
    if (dconfig && dconfig->isValid() && dconfig->keyList().contains("projectID")) {
        projectId = dconfig->value("projectID").toString();
        set_project_id(projectId.toUtf8().constData());
    }

    QString libVaDriverName = "";
    if (dconfig && dconfig->isValid() && dconfig->keyList().contains("libVaDriverName")) {
        libVaDriverName = dconfig->value("libVaDriverName").toString();
        set_libva_driver_name(libVaDriverName.toUtf8().constData());
    }

    QString libVdpauDriverName = "";
    if (dconfig && dconfig->isValid() && dconfig->keyList().contains("libVdpauDriver")) {
        libVdpauDriverName = dconfig->value("libVdpauDriver").toString();
        set_libvdpau_driver_name(libVdpauDriverName.toUtf8().constData());
    }

    if (dconfig && dconfig->isValid() && dconfig->keyList().contains("supportCameraSwitch")) {
        DataManager::instance()->setIsSupportCameraSwitch(dconfig->value("supportCameraSwitch").toBool());
    }

    if (dconfig && dconfig->isValid() && dconfig->keyList().contains("previewNoDelay")) {
        DataManager::instance()->setPreviewNoDelay(dconfig->value("previewNoDelay").toBool());
    }

    if (dconfig && dconfig->isValid() && dconfig->keyList().contains("enableUsbGroup")) {
        bool enable = dconfig->value("enableUsbGroup").toBool();
        qInfo() << "enable USB group:" << enable;
        DataManager::instance()->setEnableUsbGroup(enable);
    }

    // 是否开启8K预览通过DConfig控制，目前要求开启8K预览的厂家是希沃
    // 希沃的8K分辨率是8192x2772，希沃在8K预览的时候表现正常，在录像的时候表现异常，所以在开启8K预览的时候我们会禁用录像功能
    // 8K预览功能默认关闭，因为多个厂家的摄像头在8K预览的时候表现异常
    if (dconfig && dconfig->isValid() && dconfig->keyList().contains("enable8kPreview")) {
        bool enable = dconfig->value("enable8kPreview").toBool();
        qInfo() << "enable 8K preview:" << enable;
        DataManager::instance()->setEnable8kPreview(enable);
        set_enable_8k_preview(enable ? 1 : 0);
    }

    if (dconfig && dconfig->isValid() && dconfig->keyList().contains("deviceBlacklist")) {
        QStringList deviceBlacklist = dconfig->value("deviceBlacklist").toStringList();
        qInfo() << "device blacklist:" << deviceBlacklist;
        DataManager::instance()->setDeviceBlacklist(deviceBlacklist);
    }

    if (dconfig && dconfig->isValid() && dconfig->keyList().contains("CardKeywords")) {
        QStringList cardKeywords = GlobalUtils::parseStringListConfig(dconfig->value("CardKeywords"));
        QVector<QByteArray> keywordBytes;
        keywordBytes.reserve(cardKeywords.size());
        for (const QString &keyword : cardKeywords) {
            keywordBytes.append(keyword.toUtf8());
        }

        QVector<const char *> keywordData;
        keywordData.reserve(keywordBytes.size());
        for (const QByteArray &keyword : keywordBytes) {
            keywordData.append(keyword.constData());
        }
        qInfo() << "card keywords:" << cardKeywords;
        set_card_keywords(keywordData.data(), keywordData.size());
    }

    if (dconfig && dconfig->isValid() && dconfig->keyList().contains("preferredResolution")) {
        QString preferredResolution = dconfig->value("preferredResolution").toString();
        qInfo() << "preferred resolution:" << preferredResolution;
        if (!preferredResolution.isEmpty()) {
            DataManager::instance()->setPreferredResolution(preferredResolution);
            QSize size = DataManager::instance()->getPreferredResolution();
            if (!size.isNull()) {
                set_preferred_resolution(size.width(), size.height());
            }
        }
    }

    if (dconfig && dconfig->isValid() && dconfig->keyList().contains("useRgbData")) {
        int useRgbData = dconfig->value("useRgbData").toInt();
        if (useRgbData != -1 && useRgbData != 0 && useRgbData != 1) {
            qWarning() << "Invalid useRgbData value in config:" << useRgbData << "- mapping to default value -1 (auto)";
            useRgbData = -1; 
        }
        qInfo() << "use RGB data for preview:" << useRgbData;
        DataManager::instance()->setUseRgbData(useRgbData);
    }

    if (!libVaDriverName.isEmpty()) {
        qputenv("LIBVA_DRIVER_NAME", libVaDriverName.toLocal8Bit());
    }

    if (!libVdpauDriverName.isEmpty()) {
        qputenv("VDPAU_DRIVER", libVdpauDriverName.toLocal8Bit());
    }
#endif
    qInfo() << "mp4EncodeMode value is:" << get_pugx_status();
    qInfo() << "projectID value is:" << get_project_id();
    qInfo() << "libVaDriverName value is:" << get_libva_driver_name();
    qInfo() << "libVdpauDriverName value is:" << get_libvdpau_driver_name();
    qInfo() << "LIBVA_DRIVER_NAME value is:" << qgetenv("LIBVA_DRIVER_NAME");
    qInfo() << "VDPAU_DRIVER value is:" << qgetenv("VDPAU_DRIVER");
    if (mp4Encode == -1) {
        //判断是否是X机型
        QStringList options;
        options << QString(QStringLiteral("-c"));
        options << QString(QStringLiteral("dmidecode -t 11 | grep 'String 4' | awk '{print $NF}' && "
                                          "dmidecode -s system-product-name|awk '{print $NF}'"));
        QProcess process;
        process.start(QString(QStringLiteral("bash")), options);
        process.waitForFinished();
        process.waitForReadyRead();
        QByteArray tempArray = process.readAllStandardOutput();
        char *charTemp = tempArray.data();
        QString str_output = QString(QLatin1String(charTemp));
        process.close();

        if (str_output.contains("PGUX", Qt::CaseInsensitive)) {
            mp4Encode = 1;
            qDebug() << "this is PGUX";
        } else {
            mp4Encode = 0;
        }
        qInfo() << "process find mp4EncodeMode value is:" << get_pugx_status();
    }

    set_pugx_status(mp4Encode);
    qInfo() << "last mp4EncodeMode value is:" << get_pugx_status();

    QTime time;
    time.start();
    QString lutDir = LUT_DIR;
    initFilters(lutDir.toStdString().c_str());
    qDebug() << QString("initFilters cost %1 ms").arg(time.elapsed());

    CApplication a(argc, argv);
    // 注册信号处理函数
    // 放在此处，是为了确保Application已经创建了实例
    signal(SIGTERM, handleSignal);  // kill默认发送的信号
    //gst_init(&argc, &argv);

    qApp->setObjectName("deepin-camera");
#ifndef __mips__
    qApp->setAttribute(Qt::AA_UseHighDpiPixmaps);
    // overwrite DApplication default value
    qApp->setAttribute(Qt::AA_ForceRasterWidgets, false);
#endif

    qApp->setAttribute(Qt::AA_UseHighDpiPixmaps);
    qApp->setOrganizationName("deepin");
    //设置应用名称
    qApp->setApplicationName("deepin-camera");
    //加载翻译
    qApp->loadTranslator(QList<QLocale>() << QLocale::system());
    //设置程序名称
    qApp->setApplicationDisplayName(QObject::tr("Camera"));
    //设置产品名称
    qApp->setProductName(QObject::tr("Camera"));
    //版本
    qApp->setApplicationVersion(DApplication::buildVersion(VERSION));
    qWarning() << "Version:" << DApplication::buildVersion(VERSION);
    QIcon myIcon = QIcon::fromTheme("deepin-camera");
    qApp->setWindowIcon(myIcon);
    qApp->setProductIcon(myIcon);//08月21获悉已添加到系统，故更改为从系统获取

    //应用描述
    qApp->setApplicationDescription(QObject::tr("Camera is an image and video capture utility using your PC camera or webcam."));

    dc::Settings::get().init();

    DApplicationSettings saveTheme;

    if (!qApp->setSingleInstance("deepin-camera")) {
        qDebug() << "another deepin camera instance has started";
        QDBusInterface iface("com.deepin.camera", QDir::separator(), "com.deepin.camera");
        if (iface.isValid()) {
            qDebug() << "deepin-camera raise";
            iface.asyncCall("Raise");
        }

        exit(0);
    }

    CMainWindow w;
    a.setMainWindow(&w);

    Dtk::Widget::moveToCenter(&w);
    w.setWayland(bWayland);
    //判断是否是平板环境
    if (CamApp->isPanelEnvironment())
        w.showMaximized();
    else
        w.setMinimumSize(CMainWindow::minWindowWidth, CMainWindow::minWindowHeight);

    w.show();
    w.loadAfterShow();

    ApplicationAdaptor adaptor(&w);
    QDBusConnection::sessionBus().registerService("com.deepin.camera");
    QDBusConnection::sessionBus().registerObject(QDir::separator(), &w);

    return qApp->exec();
}
