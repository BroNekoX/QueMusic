// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
//
#include "AccountManager.h"

#include "../api/ApiHttp.h"
#include "daemon/ProcessMode.h"
#include "ipc/IpcClient.h"
#include "ipc/IpcProtocol.h"
#include "platform/KugouApi.h"
#include "platform/QQMusicApi.h"
#include "apihelper.h"
#include "AppSettings.h"
#include "DbService.h"

#include <QCoreApplication>
#include <QFile>
#include <QScopedValueRollback>
#include <QStandardPaths>
#include <QtConcurrent>
#include <QDateTime>
#include <QDebug>
#include <QDesktopServices>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QRegularExpression>
#include <QNetworkAccessManager>
#include <QNetworkCookie>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRandomGenerator>
#include <QUrlQuery>

namespace {
const char *kUa = "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
                  "(KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36";
} // namespace

AccountManager::AccountManager(QObject *parent)
    : QObject(parent)
{
    m_nam = new QNetworkAccessManager(this);
    m_jar = m_nam->cookieJar(); // QNetworkAccessManager 自带 jar

    m_neteasePollTimer = new QTimer(this);
    // 4 秒一次：原 2 秒过于频繁，轮询过密会累积风控评分
    m_neteasePollTimer->setInterval(4000);
    connect(m_neteasePollTimer, &QTimer::timeout, this, &AccountManager::pollNetease);

    // 网易云登录统一走 QCloudMusicApi（login_qr_* 接口），由其内部维护 cookie
    m_api = new ApiHelper();

    m_kugouPollTimer = new QTimer(this);
    m_kugouPollTimer->setInterval(3000);
    connect(m_kugouPollTimer, &QTimer::timeout, this, &AccountManager::pollKugou);

    m_bilibiliPollTimer = new QTimer(this);
    m_bilibiliPollTimer->setInterval(2500);
    connect(m_bilibiliPollTimer, &QTimer::timeout, this, &AccountManager::pollBilibili);

    // Spotify web 凭证约 1 小时过期：定时用 sp_dc 换新
    m_spotifyTokenTimer = new QTimer(this);
    m_spotifyTokenTimer->setInterval(40 * 60 * 1000);
    connect(m_spotifyTokenTimer, &QTimer::timeout, this, &AccountManager::refreshSpotifyToken);

    // 登录态与数据库同目录：AppData 可写时在用户数据目录，便携版落在 exe/data
    const QString dataDir = DbService::dataDir();
    m_configPath = dataDir + QStringLiteral("/Account.ini");
    if (!QFile::exists(m_configPath)) {
        // 旧版本写在 exe 目录，上一版曾写在 ConfigLocation，两者都迁移一次
        const QStringList legacy{
            QCoreApplication::applicationDirPath() + QStringLiteral("/Account.ini"),
            QStandardPaths::writableLocation(QStandardPaths::ConfigLocation)
                + QStringLiteral("/BroNekoX/Account.ini"),
        };
        for (const QString &path : legacy) {
            if (path != m_configPath && QFile::exists(path)) {
                QFile::copy(path, m_configPath);
                break;
            }
        }
    }

    {
        const QScopedValueRollback<bool> initGuard(m_initializing, true);
        loadPersisted();
    }

    // 把「客户端身份 + 已登录 cookie」注入 SDK 全局 cookie，未登录也补身份
    m_api->set_cookie(mergeNeteaseIdentity(m_neteaseCookie));

    if (isUiClient()) {
        connect(IpcClient::instance(), &IpcClient::eventReceived, this,
                [this](const QString &event, const QCborMap &) {
                    if (event == IpcEvent::AccountReload)
                        reloadFromDisk();
                });
    }

    // 启动即后台取设备凭证，避免首次登录被风控拦截
    (void)QtConcurrent::run(&m_pool, [this]() { ensureNeteaseAnonymousToken(); });
}

AccountManager::~AccountManager()
{
    m_neteaseCancelled = 1;
    if (m_neteasePollTimer)
        m_neteasePollTimer->stop();
    if (m_kugouPollTimer)
        m_kugouPollTimer->stop();
    // 等登录任务退出：worker 捕获裸 this，线程还在跑就析构会 UAF
    m_pool.waitForDone();
    // m_api 由进程退出时自然释放，这里不主动 delete 以免与后台线程的阻塞 invoke 竞争
}

// 通用：把 cookie 字符串写回 QNAM 的 jar，供后续搜索/播放等请求带上登录态
void AccountManager::storeNeteaseCookieString(const QString &cookieStr)
{
    m_neteaseCookie = mergeNeteaseIdentity(cookieStr);
    writeNeteaseCookiesToJar(m_neteaseCookie);
    m_api->set_cookie(m_neteaseCookie);
}

// "a=1; b=2" 形式的 Cookie 写进 QNAM 的 jar，供后续请求自动携带
void AccountManager::writeNeteaseCookiesToJar(const QString &cookie)
{
    if (cookie.isEmpty())
        return;
    QList<QNetworkCookie> cookies;
    const QStringList parts = cookie.split(QLatin1Char(';'), Qt::SkipEmptyParts);
    for (const QString &p : parts) {
        const QString t = p.trimmed();
        const int eq = t.indexOf(QLatin1Char('='));
        if (eq <= 0)
            continue;
        QNetworkCookie c(t.left(eq).trimmed().toUtf8(), t.mid(eq + 1).trimmed().toUtf8());
        c.setDomain(QStringLiteral(".music.163.com"));
        c.setPath(QStringLiteral("/"));
        cookies << c;
    }
    m_jar->setCookiesFromUrl(cookies, QUrl(QStringLiteral("https://music.163.com")));
}

// 持久化 deviceId：SDK 默认每进程随机生成，服务端会判「反复换设备」触发风控
QString AccountManager::ensureNeteaseDeviceId()
{
    if (!m_neteaseDeviceId.isEmpty())
        return m_neteaseDeviceId;

    SettingsFile s(m_configPath);
    m_neteaseDeviceId = s.value(QStringLiteral("Netease"), QStringLiteral("deviceId")).toString().trimmed();

    if (m_neteaseDeviceId.isEmpty()) {
        static const QString hex = QStringLiteral("0123456789ABCDEF");
        for (int i = 0; i < 52; ++i) // 与 SDK 生成格式一致（52 位大写 hex）
            m_neteaseDeviceId.append(hex.at(QRandomGenerator::global()->bounded(hex.size())));
        SettingsFile w(m_configPath);
        w.setValue(QStringLiteral("Netease"), QStringLiteral("deviceId"), m_neteaseDeviceId);
        w.sync();
    }
    return m_neteaseDeviceId;
}

// 补客户端身份：os=pc + 持久 deviceId（替换 SDK 随机值与外部导入的 os）
QString AccountManager::mergeNeteaseIdentity(const QString &cookie) const
{
    QStringList out;
    const QStringList parts = cookie.split(QLatin1Char(';'), Qt::SkipEmptyParts);
    for (const QString &raw : parts) {
        const QString p = raw.trimmed();
        if (p.isEmpty())
            continue;
        const int eq = p.indexOf(QLatin1Char('='));
        const QString key = eq > 0 ? p.left(eq).trimmed() : p;
        if (key.compare(QStringLiteral("deviceId"), Qt::CaseInsensitive) == 0
            || key.compare(QStringLiteral("os"), Qt::CaseInsensitive) == 0) {
            continue; // 丢弃旧值，统一由下面两个字段决定
        }
        out << p;
    }
    out << QStringLiteral("deviceId=") + m_neteaseDeviceId;
    out << QStringLiteral("os=pc");
    if (!m_neteaseAnonymousToken.isEmpty())
        out << QStringLiteral("MUSIC_A=") + m_neteaseAnonymousToken;
    return out.join(QStringLiteral("; "));
}

// 设备匿名注册换 MUSIC_A：缺它登录类接口会被网易云判为异常设备
void AccountManager::ensureNeteaseAnonymousToken()
{
    if (!m_neteaseAnonymousToken.isEmpty())
        return;
    if (!m_neteaseAnonBusy.testAndSetAcquire(0, 1))
        return; // 已有线程在注册，不重复注册

    const QVariantMap res = m_api->invoke(QStringLiteral("register_anonimous"), QVariantMap());
    const QVariantMap body = res.value(QStringLiteral("body")).toMap();
    QString token = body.value(QStringLiteral("token")).toString().trimmed();

    if (token.isEmpty()) { // 兜底：从返回的 set-cookie 里挑 MUSIC_A
        const QStringList parts = res.value(QStringLiteral("cookie"))
                                      .toString()
                                      .split(QLatin1Char(';'), Qt::SkipEmptyParts);
        for (const QString &part : parts) {
            const QString t = part.trimmed();
            if (t.startsWith(QStringLiteral("MUSIC_A="), Qt::CaseInsensitive)) {
                token = t.mid(8).trimmed();
                break;
            }
        }
    }

    if (token.isEmpty()) {
        qWarning().noquote() << QStringLiteral("[网易云] 设备匿名注册失败 status=%1 code=%2 message=%3")
                                    .arg(res.value(QStringLiteral("status")).toInt())
                                    .arg(body.value(QStringLiteral("code")).toInt())
                                    .arg(body.value(QStringLiteral("message")).toString());
    } else {
        m_neteaseAnonymousToken = token;
        SettingsFile s(m_configPath);
        s.setValue(QStringLiteral("Netease"), QStringLiteral("anonymousToken"), token);
        s.sync();
        m_api->set_cookie(mergeNeteaseIdentity(m_neteaseCookie));
        qWarning() << "[网易云] 设备匿名注册成功，已获取 MUSIC_A";
    }
    m_neteaseAnonBusy.storeRelease(0);
}

// 账号信息接口：既用于扫码登录成功后刷新昵称/头像，也用于校验手工填入的 Cookie
void AccountManager::verifyNeteaseLogin()
{
    QNetworkRequest req(QUrl(QStringLiteral("https://music.163.com/api/nuser/account/get")));
    req.setRawHeader("User-Agent", kUa);
    req.setRawHeader("Referer", "https://music.163.com/");
    QNetworkReply *reply = m_nam->get(req);
    connect(reply, &QNetworkReply::finished, this, [this, reply] { onNeteaseProfile(reply); });
}

// 备用登录①：粘贴含 MUSIC_U 的 Cookie（扫码被风控拦截时的兜底，登录态交由账号信息接口校验）
void AccountManager::loginNeteaseWithCookie(const QString &cookie)
{
    const QString c = cookie.trimmed();
    if (c.isEmpty()) {
        setNeteaseQr(QrError, QStringLiteral("请先粘贴 Cookie"));
        return;
    }
    if (!c.contains(QStringLiteral("MUSIC_U"))) {
        setNeteaseQr(QrError, QStringLiteral("Cookie 里没有 MUSIC_U，请复制完整 Cookie"));
        return;
    }
    m_neteasePollTimer->stop();
    storeNeteaseCookieString(c);
    m_neteaseLoggedIn = true;
    m_neteaseNickname = QStringLiteral("网易云音乐用户");
    m_neteaseCookieVerifying = true; // 校验失败会自动撤销登录态
    persistNetease();
    setNeteaseQr(QrWaiting, QStringLiteral("正在校验 Cookie…"));
    emit neteaseLoginChanged();
    verifyNeteaseLogin();
}

// 备用登录②：发送短信验证码
void AccountManager::sendNeteaseCaptcha(const QString &phone)
{
    const QString p = phone.trimmed();
    if (p.isEmpty()) {
        setNeteaseQr(QrError, QStringLiteral("请先填写手机号"));
        return;
    }
    m_neteasePollTimer->stop();
    setNeteaseQr(QrWaiting, QStringLiteral("正在发送验证码…"));
    (void)QtConcurrent::run(&m_pool, [this, p]() {
        ensureNeteaseAnonymousToken(); // 先备好设备凭证
        const QVariantMap res = m_api->invoke(
            QStringLiteral("captcha_sent"),
            QVariantMap{{QStringLiteral("cellphone"), p}, {QStringLiteral("ctcode"), QStringLiteral("86")}});
        const QVariantMap body = res.value(QStringLiteral("body")).toMap();
        const bool ok = res.value(QStringLiteral("status")).toInt() == 200
                        && (body.value(QStringLiteral("code")).toInt() == 200
                            || body.value(QStringLiteral("data")).toBool());
        const QString msg = body.value(QStringLiteral("message")).toString();
        if (!ok)
            qWarning().noquote() << QStringLiteral("[网易云] 发送验证码失败 status=%1 code=%2 message=%3")
                                        .arg(res.value(QStringLiteral("status")).toInt())
                                        .arg(body.value(QStringLiteral("code")).toInt())
                                        .arg(msg);
        QMetaObject::invokeMethod(
            this,
            [this, ok, msg] {
                setNeteaseQr(ok ? QrWaiting : QrError,
                             ok ? QStringLiteral("验证码已发送，请查看短信")
                                : QStringLiteral("验证码发送失败：%1")
                                      .arg(msg.isEmpty() ? QStringLiteral("请稍后重试") : msg));
            },
            Qt::QueuedConnection);
    });
}

// 备用登录③：手机号 + 验证码登录
void AccountManager::loginNeteaseWithCellphone(const QString &phone, const QString &captcha)
{
    const QString p = phone.trimmed();
    const QString code = captcha.trimmed();
    if (p.isEmpty() || code.isEmpty()) {
        setNeteaseQr(QrError, QStringLiteral("请填写手机号与验证码"));
        return;
    }
    m_neteasePollTimer->stop();
    m_neteaseVerifyUrl.clear();
    setNeteaseQr(QrWaiting, QStringLiteral("正在登录…"));
    (void)QtConcurrent::run(&m_pool, [this, p, code]() {
        ensureNeteaseAnonymousToken(); // 缺 MUSIC_A 会被判"登录存在安全风险"
        const QVariantMap res = m_api->invoke(
            QStringLiteral("login_cellphone"),
            QVariantMap{{QStringLiteral("phone"), p},
                        {QStringLiteral("countrycode"), QStringLiteral("86")},
                        {QStringLiteral("captcha"), code}});
        const QVariantMap body = res.value(QStringLiteral("body")).toMap();
        const int bcode = body.value(QStringLiteral("code")).toInt();
        const QString cookie = res.value(QStringLiteral("cookie")).toString();
        const QString msg = body.value(QStringLiteral("message")).toString();
        if (bcode != 200) {
            // 打完整响应体：风控码的真实原因只在 body 里，message 只是白话
            const QString bodyJson = QString::fromUtf8(
                QJsonDocument(QJsonObject::fromVariantMap(body)).toJson(QJsonDocument::Compact));
            qWarning().noquote() << QStringLiteral("[网易云] 手机号登录失败 status=%1 code=%2 message=%3 cookie=%4 MUSIC_A=%5 body=%6")
                                        .arg(res.value(QStringLiteral("status")).toInt())
                                        .arg(bcode).arg(msg)
                                        .arg(cookie.isEmpty() ? QStringLiteral("空") : QStringLiteral("非空"))
                                        .arg(m_neteaseAnonymousToken.isEmpty() ? QStringLiteral("无") : QStringLiteral("有"))
                                        .arg(bodyJson.left(900));
        }
        // 账号安全风险拦截时网易云返回的验证页：只在失败响应里给，别丢
        const QString verifyUrl = body.value(QStringLiteral("redirectUrl")).toString();
        QMetaObject::invokeMethod(
            this,
            [this, bcode, cookie, msg, verifyUrl] {
                const bool urlChanged = (m_neteaseVerifyUrl != verifyUrl);
                m_neteaseVerifyUrl = verifyUrl;
                if (bcode != 200 || cookie.isEmpty()) {
                    setNeteaseQr(QrError,
                                 verifyUrl.isEmpty()
                                     ? QStringLiteral("登录失败：%1")
                                           .arg(msg.isEmpty() ? QStringLiteral("验证码错误或已过期") : msg)
                                     : QStringLiteral("账号被判定存在安全风险，请用手机 App 扫码完成验证后再登录"));
                    if (urlChanged)
                        emit neteaseQrChanged();
                    return;
                }
                storeNeteaseCookieString(cookie);
                m_neteaseLoggedIn = true;
                m_neteaseNickname = QStringLiteral("网易云音乐用户");
                persistNetease();
                setNeteaseQr(QrSuccess, QStringLiteral("登录成功"));
                emit neteaseLoginChanged();
                emit message(QStringLiteral("网易云账号登录成功"), 1);
                verifyNeteaseLogin();
            },
            Qt::QueuedConnection);
    });
}

// 通用：酷狗 web 签名 GET

void AccountManager::kugouGet(const QString &baseUrl, const QString &path,
                              const QJsonObject &customParams)
{
    QJsonObject params;
    params.insert(QStringLiteral("dfid"), m_kugouDfid);
    params.insert(QStringLiteral("mid"), m_kugouMid);
    params.insert(QStringLiteral("uuid"), QStringLiteral("-"));
    params.insert(QStringLiteral("appid"), 1001);
    params.insert(QStringLiteral("clientver"), 20489);
    params.insert(QStringLiteral("clienttime"), QString::number(QDateTime::currentSecsSinceEpoch()));

    const QStringList customKeys = customParams.keys();
    for (const QString &k : customKeys)
        params.insert(k, customParams.value(k).toVariant().toString());

    QByteArray sig = KugouApi::signature(params.toVariantMap(), KugouApi::SaltWeb);
    params.insert(QStringLiteral("signature"), QString::fromLatin1(sig));

    QUrlQuery query;
    const QStringList keys = params.keys();
    for (const QString &k : keys)
        query.addQueryItem(k, params.value(k).toVariant().toString());

    QUrl url(baseUrl + path);
    url.setQuery(query);

    QNetworkRequest req(url);
    req.setRawHeader("User-Agent", kUa);
    req.setRawHeader("Accept-Encoding", "identity"); // 避免 gzip，方便直接解析 JSON
    req.setRawHeader("dfid", m_kugouDfid.toUtf8());
    req.setRawHeader("clienttime", params.value(QStringLiteral("clienttime")).toVariant().toString().toUtf8());
    req.setRawHeader("mid", m_kugouMid.toUtf8());
    req.setRawHeader("kg-rc", "1");
    req.setRawHeader("kg-thash", "5d816a0");
    req.setRawHeader("kg-rec", "1");
    req.setRawHeader("kg-rf", "B9EDA08A64250DEFFBCADDEE00F8F25F");
    QNetworkReply *reply = m_nam->get(req);
    if (path.contains(QStringLiteral("qrcode")) && !path.contains(QStringLiteral("userinfo"))) {
        connect(reply, &QNetworkReply::finished, this,
                [this, reply] { onKugouKey(reply); });
    } else {
        connect(reply, &QNetworkReply::finished, this,
                [this, reply] { onKugouPoll(reply); });
    }
}


void AccountManager::startNeteaseQrLogin()
{
    m_neteasePollTimer->stop();
    m_neteaseCancelled = 0;
    m_neteaseUnikey.clear();
    setNeteaseQr(QrWaiting, QStringLiteral("正在获取二维码…"));

    // 登录走 QCloudMusicApi 的 login_qr_* 接口（同步阻塞），放到线程池执行避免卡 UI
    (void)QtConcurrent::run(&m_pool, [this]() { neteaseFetchQrWorker(); });
}

void AccountManager::neteaseFetchQrWorker()
{
    if (m_neteaseCancelled.loadAcquire())
        return;
    if (!m_neteaseBusy.testAndSetAcquire(0, 1))
        return;

    ensureNeteaseAnonymousToken(); // 缺设备凭证 unikey 会被风控直接拒

    QVariantMap keyRes = m_api->invoke(QStringLiteral("login_qr_key"), QVariantMap());
    QString unikey;
    if (keyRes[QStringLiteral("status")].toInt() == 200 &&
        keyRes[QStringLiteral("body")].toMap()[QStringLiteral("code")].toInt() == 200) {
        unikey = keyRes[QStringLiteral("body")].toMap()
                     [QStringLiteral("unikey")].toString();
    }
    if (unikey.isEmpty()) {
        m_neteaseBusy.storeRelease(0);
        qWarning().noquote() << QStringLiteral("[网易云] 获取二维码 unikey 失败 status=%1 code=%2 message=%3")
                                    .arg(keyRes.value(QStringLiteral("status")).toInt())
                                    .arg(keyRes.value(QStringLiteral("body")).toMap().value(QStringLiteral("code")).toInt())
                                    .arg(keyRes.value(QStringLiteral("body")).toMap().value(QStringLiteral("message")).toString());
        QMetaObject::invokeMethod(this, "onNeteaseFetchError", Qt::QueuedConnection,
                                  Q_ARG(QString, QStringLiteral("获取二维码失败（可能被网易云风控拦截），"
                                                                "可改用手机号或 Cookie 登录")));
        return;
    }

    if (m_neteaseCancelled.loadAcquire()) {
        m_neteaseBusy.storeRelease(0);
        return;
    }

    QVariantMap createRes = m_api->invoke(
        QStringLiteral("login_qr_create"),
        QVariantMap{{QStringLiteral("key"), unikey}});
    QString qrurl;
    if (createRes[QStringLiteral("status")].toInt() == 200 &&
        createRes[QStringLiteral("body")].toMap()[QStringLiteral("code")].toInt() == 200) {
        qrurl = createRes[QStringLiteral("body")].toMap()
                    [QStringLiteral("qrurl")].toString();
    }
    m_neteaseBusy.storeRelease(0);

    if (qrurl.isEmpty()) {
        QMetaObject::invokeMethod(this, "onNeteaseFetchError", Qt::QueuedConnection,
                                  Q_ARG(QString, QStringLiteral("生成二维码失败，请重试")));
        return;
    }

    QMetaObject::invokeMethod(this, "onNeteaseQrFetched", Qt::QueuedConnection,
                              Q_ARG(QString, unikey), Q_ARG(QString, qrurl));
}

void AccountManager::cancelNeteaseQrLogin()
{
    m_neteaseCancelled = 1;
    m_neteasePollTimer->stop();
}

void AccountManager::logoutNetease()
{
    // 置取消位并清 unikey：否则在途轮询结果回来会被当成登录成功，退出后又变回已登录
    cancelNeteaseQrLogin();
    m_neteaseUnikey.clear();
    m_neteaseLoggedIn = false;
    m_neteaseNickname.clear();
    m_neteaseAvatar.clear();
    m_neteaseCookie.clear();
    m_jar->deleteCookie(QNetworkCookie(QStringLiteral("MUSIC_U").toUtf8(), QByteArray()));
    m_jar->setCookiesFromUrl({}, QUrl(QStringLiteral("https://music.163.com")));

    clearLoginSettings(QStringLiteral("Netease"));
    m_neteaseVerifyUrl.clear();

    setNeteaseQr(QrWaiting, QStringLiteral("已退出登录"));
    emit neteaseLoginChanged();
    emit message(QStringLiteral("已退出网易云账号"), 0);
}

void AccountManager::openNeteaseVerifyUrl()
{
    if (m_neteaseVerifyUrl.isEmpty())
        return;
    QDesktopServices::openUrl(QUrl(m_neteaseVerifyUrl));
}

void AccountManager::pollNetease()
{
    if (m_neteaseCancelled.loadAcquire() || m_neteaseUnikey.isEmpty()) {
        m_neteasePollTimer->stop();
        return;
    }
    if (m_neteaseQrDeadlineMs > 0 && QDateTime::currentMSecsSinceEpoch() > m_neteaseQrDeadlineMs) {
        m_neteasePollTimer->stop();
        setNeteaseQr(QrExpired, QStringLiteral("二维码已过期，请点击重新获取"));
        return;
    }
    // 登录走 QCloudMusicApi，invoke 为阻塞调用，放到线程池执行避免卡 UI
    const QString key = m_neteaseUnikey;
    (void)QtConcurrent::run(&m_pool, [this, key]() { neteasePollWorker(key); });
}

void AccountManager::onNeteaseQrFetched(const QString &unikey, const QString &qrurl)
{
    if (m_neteaseCancelled.loadAcquire())
        return;
    m_neteaseUnikey = unikey;
    m_neteasePollFails = 0;
    m_neteaseQrDeadlineMs = QDateTime::currentMSecsSinceEpoch() + 3 * 60 * 1000; // 3 分钟有效
    setNeteaseQr(QrWaiting, QStringLiteral("请使用网易云音乐App扫码登录"), qrurl);
    m_neteasePollTimer->start();
}

void AccountManager::onNeteaseFetchError(const QString &msg)
{
    if (m_neteaseCancelled.loadAcquire())
        return;
    setNeteaseQr(QrError, msg);
}

void AccountManager::onNeteasePollResult(int code, const QString &cookie,
                                        const QString &nickname, const QString &msg)
{
    if (m_neteaseCancelled.loadAcquire())
        return;
    switch (code) {
    case 800: // 过期
        m_neteasePollTimer->stop();
        setNeteaseQr(QrExpired, QStringLiteral("二维码已过期，请点击重新获取"));
        break;
    case 801: // 等待
        m_neteasePollFails = 0;
        setNeteaseQr(QrWaiting, QStringLiteral("请使用网易云音乐App扫码登录"));
        break;
    case 802: // 已扫码
        m_neteasePollFails = 0;
        setNeteaseQr(QrScanned, nickname.isEmpty() ? QStringLiteral("已扫码，请在手机上确认")
                                                    : QStringLiteral("%1 正在确认登录").arg(nickname));
        break;
    case 803: { // 成功
        m_neteasePollTimer->stop();
        storeNeteaseCookieString(cookie); // 内部已统一身份（os=pc + 稳定 deviceId）
        m_neteaseLoggedIn = true;
        persistNetease();
        setNeteaseQr(QrSuccess, QStringLiteral("登录成功"));
        emit neteaseLoginChanged();
        emit message(QStringLiteral("网易云账号登录成功"), 1);
        verifyNeteaseLogin(); // 异步刷新昵称/头像
        break;
    }
    default:
        qWarning().noquote() << QStringLiteral("[网易云] 扫码轮询异常 code=%1 message=%2").arg(code).arg(msg);
        // 801/802 之外的未知状态多是风控拦截：连续几次就停手，避免继续刷分
        if (++m_neteasePollFails >= 3) {
            m_neteasePollTimer->stop();
            setNeteaseQr(QrError, QStringLiteral("网易云拒绝了本次登录（扫码环境被风控拦截），"
                                                 "可改用手机号或 Cookie 登录"));
        } else {
            setNeteaseQr(QrWaiting, msg.isEmpty() ? QStringLiteral("登录状态异常，正在重试…") : msg);
        }
        break;
    }
}

void AccountManager::neteasePollWorker(const QString &key)
{
    if (m_neteaseCancelled.loadAcquire())
        return;
    if (!m_neteaseBusy.testAndSetAcquire(0, 1))
        return; // 上一次轮询未结束，跳过本次

    QVariantMap res = m_api->invoke(QStringLiteral("login_qr_check"),
                                    QVariantMap{{QStringLiteral("key"), key}});
    m_neteaseBusy.storeRelease(0);

    const QVariantMap body = res[QStringLiteral("body")].toMap();
    const int code = body[QStringLiteral("code")].toInt();
    const QString cookie = res[QStringLiteral("cookie")].toString();
    const QString nickname = body[QStringLiteral("nickname")].toString();
    const QString msg = body[QStringLiteral("message")].toString();

    QMetaObject::invokeMethod(this, "onNeteasePollResult", Qt::QueuedConnection,
                              Q_ARG(int, code), Q_ARG(QString, cookie),
                              Q_ARG(QString, nickname), Q_ARG(QString, msg));
}

void AccountManager::onNeteaseProfile(QNetworkReply *reply)
{
    reply->deleteLater();
    const QJsonObject obj = reply->error() == QNetworkReply::NoError
                                ? QJsonDocument::fromJson(reply->readAll()).object()
                                : QJsonObject();
    const QJsonObject profile = obj.value(QStringLiteral("profile")).toObject();
    const bool ok = obj.value(QStringLiteral("code")).toInt() == 200 && !profile.isEmpty();
    if (!ok) {
        // 粘贴 Cookie 校验失败：撤销登录态并提示；扫码后刷新失败则静默
        if (!m_neteaseCookieVerifying)
            return;
        m_neteaseCookieVerifying = false;
        m_neteaseLoggedIn = false;
        m_neteaseCookie.clear();
        m_neteaseNickname.clear();
        m_neteaseAvatar.clear();
        m_jar->setCookiesFromUrl({}, QUrl(QStringLiteral("https://music.163.com")));
        persistNetease();
        setNeteaseQr(QrError, QStringLiteral("Cookie 无效或已过期，请重新获取"));
        emit message(QStringLiteral("网易云 Cookie 校验失败"), 3);
        emit neteaseLoginChanged();
        return;
    }
    m_neteaseCookieVerifying = false;
    m_neteaseNickname = profile.value(QStringLiteral("nickname")).toString();
    m_neteaseAvatar = profile.value(QStringLiteral("avatarUrl")).toString();
    if (m_neteaseNickname.isEmpty())
        m_neteaseNickname = QStringLiteral("网易云音乐用户");
    persistNetease();
    emit neteaseLoginChanged();
}


void AccountManager::startKugouQrLogin()
{
    m_kugouPollTimer->stop();
    m_kugouKey.clear();

    ensureKugouDevice();

    setKugouQr(QrWaiting, QStringLiteral("正在获取二维码…"));

    QJsonObject custom;
    custom.insert(QStringLiteral("appid"), 1001);
    custom.insert(QStringLiteral("type"), 1);
    custom.insert(QStringLiteral("plat"), 4);
    // 概念版（lite）登录：二维码落地页用概念版 appid 3116，签发概念版 token
    custom.insert(QStringLiteral("qrcode_txt"),
                 QStringLiteral("https://h5.kugou.com/apps/loginQRCode/html/index.html?appid=3116&"));
    custom.insert(QStringLiteral("srcappid"), 2919);
    custom.insert(QStringLiteral("clientver"), 11440);
    kugouGet(QStringLiteral("https://login-user.kugou.com"),
             QStringLiteral("/v2/qrcode"), custom);
}

void AccountManager::cancelKugouQrLogin()
{
    m_kugouPollTimer->stop();
}

void AccountManager::logoutKugou()
{
    m_kugouPollTimer->stop();
    m_kugouLoggedIn = false;
    m_kugouNickname.clear();
    m_kugouAvatar.clear();
    m_kugouCookie.clear();

    clearLoginSettings(QStringLiteral("Kugou"));

    setKugouQr(QrWaiting, QStringLiteral("已退出登录"));
    emit kugouLoginChanged();
    emit message(QStringLiteral("已退出酷狗账号"), 0);
}

void AccountManager::pollKugou()
{
    if (m_kugouKey.isEmpty())
        return;
    QJsonObject custom;
    custom.insert(QStringLiteral("plat"), 4);
    custom.insert(QStringLiteral("appid"), 3116); // 概念版
    custom.insert(QStringLiteral("srcappid"), 2919);
    custom.insert(QStringLiteral("qrcode"), m_kugouKey);
    custom.insert(QStringLiteral("clientver"), 11440);
    kugouGet(QStringLiteral("https://login-user.kugou.com"),
             QStringLiteral("/v2/get_userinfo_qrcode"), custom);
}

void AccountManager::onKugouKey(QNetworkReply *reply)
{
    reply->deleteLater();
    if (reply->error() != QNetworkReply::NoError) {
        qWarning() << "[kugou] qrcode 网络错误:" << reply->errorString();
        setKugouQr(QrError, QStringLiteral("网络错误：%1").arg(reply->errorString()));
        return;
    }
    QByteArray raw = reply->readAll();
    QJsonObject obj = QJsonDocument::fromJson(raw).object();
    if (obj.value(QStringLiteral("status")).toInt() != 1) {
        qWarning() << "[kugou] qrcode 业务失败 status:" << obj.value("status").toInt()
                   << "errcode:" << obj.value("error_code").toInt()
                   << "errmsg:" << obj.value("error_msg").toString()
                   << obj.value("msg").toString();
        setKugouQr(QrError, QStringLiteral("获取二维码失败"));
        return;
    }
    m_kugouKey = obj.value(QStringLiteral("data")).toObject()
                     .value(QStringLiteral("qrcode")).toString();
    if (m_kugouKey.isEmpty()) {
        qWarning() << "[kugou] qrcode key 为空, data:" << QString::fromUtf8(raw).left(300);
        setKugouQr(QrError, QStringLiteral("二维码参数为空"));
        return;
    }
    // 扫码落地页：与接口 qrcode_txt 的 appid 保持一致
    QString qrText = QStringLiteral("https://h5.kugou.com/apps/loginQRCode/html/index.html?appid=3116&qrcode=")
                     + m_kugouKey;
    setKugouQr(QrWaiting, QStringLiteral("请使用酷狗音乐App扫码登录"), qrText);
    m_kugouPollTimer->start();
}

void AccountManager::onKugouPoll(QNetworkReply *reply)
{
    reply->deleteLater();
    if (reply->error() != QNetworkReply::NoError)
        return;
    QByteArray raw = reply->readAll();
    QJsonObject obj = QJsonDocument::fromJson(raw).object();
    if (obj.value(QStringLiteral("status")).toInt() != 1)
        return;
    QJsonObject data = obj.value(QStringLiteral("data")).toObject();
    int state = data.value(QStringLiteral("status")).toInt(-1);
    switch (state) {
    case 0: // 过期
        m_kugouPollTimer->stop();
        setKugouQr(QrExpired, QStringLiteral("二维码已过期，请点击重新获取"));
        break;
    case 1: // 等待
        setKugouQr(QrWaiting, QStringLiteral("请使用酷狗音乐App扫码登录"));
        break;
    case 2: // 已扫码
        setKugouQr(QrScanned, QStringLiteral("已扫码，请在手机上确认登录"));
        break;
    case 4: { // 成功
        m_kugouPollTimer->stop();
        // 酷狗 user_id 是 JSON 数字，QJsonValue::toString() 拿不到，必须 toVariant()
        QString token = data.value(QStringLiteral("token")).toVariant().toString();
        // 酷狗接口返回 user_id（下划线），老版本某些端才叫 userid，两个都兼容
        QString userid = data.value(QStringLiteral("user_id")).toVariant().toString();
        if (userid.isEmpty())
            userid = data.value(QStringLiteral("userid")).toVariant().toString();
        if (token.isEmpty()) {
            setKugouQr(QrError, QStringLiteral("登录失败：未获取到凭证"));
            return;
        }
        QStringList parts;
        parts << QStringLiteral("token=%1").arg(token) << QStringLiteral("userid=%1").arg(userid);
        // 会员取址（/v6/priv_url）依赖 vip_token / vip_type，二维码登录同样会下发
        const QString vipToken = data.value(QStringLiteral("vip_token")).toString();
        const int vipType = data.value(QStringLiteral("vip_type")).toInt();
        if (!vipToken.isEmpty())
            parts << QStringLiteral("vip_token=%1").arg(vipToken);
        if (vipType > 0)
            parts << QStringLiteral("vip_type=%1").arg(vipType);
        m_kugouCookie = parts.join(QStringLiteral("; "));
        m_kugouNickname = data.value(QStringLiteral("nickname")).toString();
        if (m_kugouNickname.isEmpty())
            m_kugouNickname = QStringLiteral("酷狗用户(%1)").arg(userid);
        m_kugouAvatar = data.value(QStringLiteral("user_img")).toString();
        persistKugou();
        m_kugouLoggedIn = true;
        setKugouQr(QrSuccess, QStringLiteral("登录成功"));
        emit kugouLoginChanged();
        emit message(QStringLiteral("酷狗账号登录成功"), 1);
        break;
    }
    default:
        setKugouQr(QrError, QStringLiteral("未知扫码状态"));
        break;
    }
}


// 退出登录时清掉该平台的持久化登录态（设备标识等保留）
void AccountManager::clearLoginSettings(const QString &group)
{
    SettingsFile s(m_configPath);
    s.remove(group, QStringLiteral("cookie"));
    s.remove(group, QStringLiteral("nickname"));
    s.remove(group, QStringLiteral("avatar"));
    s.sync();
    notifyCredentialsPersisted();
}

void AccountManager::notifyCredentialsPersisted()
{
    if (m_reloadingFromRemote || m_initializing)
        return;
    if (isUiClient()) {
        IpcClient::instance()->notify(IpcMethod::AccountReload);
    } else if (isDaemon()) {
        emit credentialsPersisted();
    }
}

void AccountManager::persistNetease()
{
    SettingsFile s(m_configPath);
    s.setValue(QStringLiteral("Netease"), QStringLiteral("cookie"), m_neteaseCookie);
    s.setValue(QStringLiteral("Netease"), QStringLiteral("nickname"), m_neteaseNickname);
    s.setValue(QStringLiteral("Netease"), QStringLiteral("avatar"), m_neteaseAvatar);
    s.sync();
    notifyCredentialsPersisted();
}

void AccountManager::ensureKugouDevice()
{
    SettingsFile s(m_configPath);
    if (m_kugouGuid.isEmpty())
        m_kugouGuid = s.value(QStringLiteral("Kugou"), QStringLiteral("guid")).toString();
    if (m_kugouDfid.isEmpty())
        m_kugouDfid = s.value(QStringLiteral("Kugou"), QStringLiteral("dfid")).toString();

    bool dirty = false;
    if (m_kugouGuid.isEmpty()) {
        m_kugouGuid = KugouApi::randomGuid();
        dirty = true;
    }
    if (m_kugouDfid.isEmpty()) {
        // 酷狗 dfid 通常为 24 位大写字母+数字（与官方客户端一致）
        static const char *pool = "1234567890ABCDEFGHIJKLMNOPQRSTUVWXYZ";
        QString dfid;
        for (int i = 0; i < 24; ++i)
            dfid.append(pool[QRandomGenerator::global()->bounded(36)]);
        m_kugouDfid = dfid;
        dirty = true;
    }
    m_kugouMid = KugouApi::kugouMidFromGuid(m_kugouGuid);

    if (dirty) {
        SettingsFile w(m_configPath);
        w.setValue(QStringLiteral("Kugou"), QStringLiteral("guid"), m_kugouGuid);
        w.setValue(QStringLiteral("Kugou"), QStringLiteral("dfid"), m_kugouDfid);
        w.sync();
    }
}

void AccountManager::persistKugou()
{
    SettingsFile s(m_configPath);
    s.setValue(QStringLiteral("Kugou"), QStringLiteral("cookie"), m_kugouCookie);
    s.setValue(QStringLiteral("Kugou"), QStringLiteral("nickname"), m_kugouNickname);
    s.setValue(QStringLiteral("Kugou"), QStringLiteral("avatar"), m_kugouAvatar);
    s.setValue(QStringLiteral("Kugou"), QStringLiteral("guid"), m_kugouGuid);
    s.setValue(QStringLiteral("Kugou"), QStringLiteral("dfid"), m_kugouDfid);
    s.sync();
    notifyCredentialsPersisted();
}

void AccountManager::loadNetease()
{
    ensureNeteaseDeviceId(); // 身份先就绪，下面给 cookie 补 deviceId/os=pc

    SettingsFile s(m_configPath);
    m_neteaseAnonymousToken = s.value(QStringLiteral("Netease"), QStringLiteral("anonymousToken")).toString().trimmed();
    m_neteaseCookie = s.value(QStringLiteral("Netease"), QStringLiteral("cookie")).toString();
    m_neteaseNickname = s.value(QStringLiteral("Netease"), QStringLiteral("nickname")).toString();
    m_neteaseAvatar = s.value(QStringLiteral("Netease"), QStringLiteral("avatar")).toString();

    if (m_neteaseCookie.isEmpty()) {
        m_neteaseLoggedIn = false;
        m_jar->setCookiesFromUrl({}, QUrl(QStringLiteral("https://music.163.com")));
        if (m_api)
            m_api->set_cookie(mergeNeteaseIdentity(QString()));
        return;
    }

    const QString merged = mergeNeteaseIdentity(m_neteaseCookie);
    if (merged != m_neteaseCookie) {
        m_neteaseCookie = merged;
        persistNetease();
    }

    if (m_api)
        m_api->set_cookie(m_neteaseCookie);
    writeNeteaseCookiesToJar(m_neteaseCookie);
    m_neteaseLoggedIn = true;
    if (!m_reloadingFromRemote)
        verifyNeteaseLogin();
}

void AccountManager::loadKugou()
{
    SettingsFile s(m_configPath);
    m_kugouCookie = s.value(QStringLiteral("Kugou"), QStringLiteral("cookie")).toString();
    m_kugouNickname = s.value(QStringLiteral("Kugou"), QStringLiteral("nickname")).toString();
    m_kugouAvatar = s.value(QStringLiteral("Kugou"), QStringLiteral("avatar")).toString();
    m_kugouGuid = s.value(QStringLiteral("Kugou"), QStringLiteral("guid")).toString();
    m_kugouDfid = s.value(QStringLiteral("Kugou"), QStringLiteral("dfid")).toString();

    if (m_kugouCookie.isEmpty()) {
        m_kugouLoggedIn = false;
        return;
    }
    ensureKugouDevice();
    m_kugouLoggedIn = true;
}

void AccountManager::browserGet(const QUrl &url, const QByteArray &cookie,
                                 const QList<QPair<QByteArray, QByteArray>> &headers,
                                 const std::function<void(int, const QByteArray &)> &done)
{
    QNetworkRequest request(url);
    request.setRawHeader("User-Agent", kUa);
    request.setRawHeader("Accept", "application/json, text/plain, */*");
    if (!cookie.isEmpty()) request.setRawHeader("Cookie", cookie);
    for (const auto &header : headers) request.setRawHeader(header.first, header.second);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    request.setTransferTimeout(30000);
    QNetworkReply *reply = m_nam->get(request);
    connect(reply, &QNetworkReply::finished, this, [reply, done] {
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        done(status, reply->readAll());
        reply->deleteLater();
    });
}

void AccountManager::startSpotifyBrowserLogin()
{
    m_spotifyLoginMessage = QStringLiteral("已打开浏览器：登录后在开发者工具 → Application → Cookies "
                                           "复制 sp_dc，粘贴到下方输入框");
    emit spotifyLoginChanged();
    QDesktopServices::openUrl(QUrl("https://accounts.spotify.com/en/login"));
}

void AccountManager::loginSpotifyWithCookie(const QString &input)
{
    QString text = input.trimmed();
    if (text.startsWith(QLatin1String("Cookie:"), Qt::CaseInsensitive))
        text = text.mid(7).trimmed();
    if (text.isEmpty()) {
        m_spotifyLoginMessage = QStringLiteral("请先粘贴 sp_dc 或完整 Cookie");
        emit spotifyLoginChanged();
        return;
    }

    // 三种输入：完整 Cookie / 纯 sp_dc 值 / 已有 access token
    const QRegularExpression spDcPattern(QStringLiteral("sp_dc=([^;\\s]+)"));
    if (text.contains(QLatin1Char(';')) || spDcPattern.match(text).hasMatch()) {
        m_spotifyCookie = text;
    } else if (text.startsWith(QLatin1String("BQ"))) {
        m_spotifyLoginMessage = QStringLiteral("正在验证 Spotify 账号…");
        emit spotifyLoginChanged();
        validateSpotifyToken(text, m_spotifyCookie);
        return;
    } else {
        m_spotifyCookie = QStringLiteral("sp_dc=") + text;
    }

    m_spotifyLoginMessage = QStringLiteral("正在验证 Spotify 账号…");
    emit spotifyLoginChanged();
    refreshSpotifyToken();
}

// sp_dc 长期有效，access token 只有约 1 小时：只存 Cookie，凭证过期就换新的
void AccountManager::refreshSpotifyToken()
{
    if (m_spotifyCookie.isEmpty()) {
        m_spotifyLoginMessage = QStringLiteral("缺少 sp_dc，请重新粘贴浏览器 Cookie");
        emit spotifyLoginChanged();
        return;
    }
    const QUrl url(QStringLiteral("https://open.spotify.com/get_access_token"
                                  "?reason=transport&productType=web_player"));
    browserGet(url, m_spotifyCookie.toUtf8(),
               {{"Accept", "application/json"},
                {"app-platform", "WebPlayer"},
                {"spotify-app-version", "1.2.62.396.g0f4c1e6f"}},
               [this](int status, const QByteArray &body) {
        if (status == 0) {
            m_spotifyLoginMessage = QStringLiteral("无法连接 Spotify，请检查网络或代理");
            emit spotifyLoginChanged();
            return;
        }
        const QJsonObject object = QJsonDocument::fromJson(body).object();
        const QString token = object.value("accessToken").toString();
        if (status != 200 || token.isEmpty()) {
            m_spotifyLoginMessage = status == 401 || status == 403
                                        ? QStringLiteral("Cookie 已失效，请重新登录 Spotify")
                                        : QStringLiteral("获取 Spotify 凭证失败（HTTP %1）").arg(status);
            emit spotifyLoginChanged();
            return;
        }
        if (object.value("isAnonymous").toBool()) {
            m_spotifyLoginMessage = QStringLiteral("Cookie 无效：拿到的是匿名凭证，请确认复制的是已登录账号的 sp_dc");
            emit spotifyLoginChanged();
            return;
        }
        validateSpotifyToken(token, m_spotifyCookie);
    });
}

void AccountManager::validateSpotifyToken(const QString &token, const QString &cookie)
{
    browserGet(QUrl(QStringLiteral("https://api.spotify.com/v1/me")), {},
               {{"Authorization", "Bearer " + token.toUtf8()},
                {"Accept", "application/json"}},
               [this, token, cookie](int status, const QByteArray &body) {
        if (status == 0) {
            m_spotifyLoginMessage = QStringLiteral("无法连接 Spotify，请检查网络或代理");
            emit spotifyLoginChanged();
            return;
        }
        if (status != 200) {
            qWarning().noquote() << QStringLiteral("[spotify] /v1/me 失败 HTTP %1 %2")
                                        .arg(status)
                                        .arg(QString::fromUtf8(body.left(200)));
            m_spotifyLoginMessage = status == 401 || status == 403
                                        ? QStringLiteral("Spotify 凭证被拒绝，请重新登录")
                                        : QStringLiteral("获取 Spotify 账号信息失败（HTTP %1）").arg(status);
            emit spotifyLoginChanged();
            return;
        }
        const QJsonObject object = QJsonDocument::fromJson(body).object();
        if (object.value("id").toString().isEmpty()) {
            m_spotifyLoginMessage = QStringLiteral("Spotify 返回的账号信息不可用");
            emit spotifyLoginChanged();
            return;
        }
        const QJsonArray images = object.value("images").toArray();
        m_spotifyToken = token;
        if (!cookie.isEmpty())
            m_spotifyCookie = cookie;
        m_spotifyNickname = object.value("display_name").toString();
        if (m_spotifyNickname.isEmpty())
            m_spotifyNickname = object.value("id").toString();
        m_spotifyAvatar = images.isEmpty() ? QString()
                                           : images.first().toObject().value("url").toString();
        m_spotifyLoggedIn = true;
        m_spotifyLoginMessage = QStringLiteral("Spotify 登录成功");
        persistSpotify();
        if (!isUiClient())
            m_spotifyTokenTimer->start();
        emit spotifyLoginChanged();
        emit message(QStringLiteral("Spotify 账号登录成功"), 1);
    });
}

void AccountManager::logoutSpotify()
{
    m_spotifyTokenTimer->stop();
    m_spotifyLoggedIn = false;
    m_spotifyCookie.clear();
    m_spotifyToken.clear();
    m_spotifyNickname.clear();
    m_spotifyAvatar.clear();
    m_spotifyLoginMessage.clear();
    persistSpotify();
    emit spotifyLoginChanged();
}

void AccountManager::startAppleBrowserLogin()
{
    m_appleLoginMessage = "浏览器已打开，登录后复制含 media-user-token 的 Cookie";
    emit appleLoginChanged();
    QDesktopServices::openUrl(QUrl("https://music.apple.com/us/account/overview"));
}

void AccountManager::loginAppleWithCookie(const QString &input)
{
    const QString text = input.trimmed();
    if (text.isEmpty()) {
        m_appleLoginMessage = "请先粘贴浏览器 Cookie";
        emit appleLoginChanged();
        return;
    }
    const QRegularExpression cookiePattern("media-user-token=([^;\\s]+)");
    const QRegularExpressionMatch match = cookiePattern.match(text);
    const QString userToken = match.hasMatch() ? QUrl::fromPercentEncoding(match.captured(1).toUtf8()) : text;
    m_appleLoginMessage = "正在验证 Apple Music 账号…";
    emit appleLoginChanged();
    fetchAppleDeveloperToken([this, userToken](const QString &developerToken) {
        if (developerToken.isEmpty()) {
            m_appleLoginMessage = "Apple Music 验证失败，请稍后重试";
            emit appleLoginChanged();
            return;
        }
        validateAppleToken(userToken, developerToken);
    });
}

void AccountManager::fetchAppleDeveloperToken(const std::function<void(const QString &)> &done)
{
    if (!m_appleDeveloperToken.isEmpty()) {
        done(m_appleDeveloperToken);
        return;
    }
    browserGet(QUrl("https://music.apple.com/us/browse"), {}, {}, [this, done](int status, const QByteArray &body) {
        if (status != 200) {
            done(QString());
            return;
        }
        const QRegularExpression asset("src=\"(/assets/index[^\"']+\\.js)\"");
        const QRegularExpressionMatch match = asset.match(QString::fromUtf8(body));
        if (!match.hasMatch()) {
            done(QString());
            return;
        }
        const QUrl script("https://music.apple.com" + match.captured(1));
        browserGet(script, {}, {}, [this, done](int scriptStatus, const QByteArray &scriptBody) {
            if (scriptStatus != 200) {
                done(QString());
                return;
            }
            const QRegularExpression jwt("eyJ[A-Za-z0-9_-]{20,}\\.[A-Za-z0-9_-]{20,}\\.[A-Za-z0-9_-]{20,}");
            const QRegularExpressionMatch token = jwt.match(QString::fromUtf8(scriptBody));
            done(token.hasMatch() ? token.captured(0) : QString());
        });
    });
}

void AccountManager::validateAppleToken(const QString &userToken, const QString &developerToken)
{
    const QList<QPair<QByteArray, QByteArray>> headers{
        {"Authorization", "Bearer " + developerToken.toUtf8()},
        {"Media-User-Token", userToken.toUtf8()},
        {"Origin", "https://music.apple.com"}
    };
    browserGet(QUrl("https://amp-api.music.apple.com/v1/me"), {}, headers,
               [this, userToken, developerToken](int status, const QByteArray &body) {
        if (status != 200) {
            m_appleDeveloperToken.clear();
            m_appleLoginMessage = "Apple Music 登录失败，Cookie 可能已失效";
            emit appleLoginChanged();
            return;
        }
        const QJsonArray data = QJsonDocument::fromJson(body).object().value("data").toArray();
        const QJsonObject attributes = data.isEmpty() ? QJsonObject() : data.first().toObject().value("attributes").toObject();
        QString avatar = attributes.value("artwork").toObject().value("url").toString();
        avatar.replace("{w}", "300").replace("{h}", "300");
        m_appleUserToken = userToken;
        m_appleDeveloperToken = developerToken;
        m_appleNickname = attributes.value("name").toString();
        if (m_appleNickname.isEmpty()) m_appleNickname = "Apple Music 用户";
        m_appleAvatar = avatar;
        m_appleLoggedIn = true;
        m_appleLoginMessage = "Apple Music 登录成功";
        persistApple();
        emit appleLoginChanged();
        emit message(QStringLiteral("Apple Music 账号登录成功"), 1);
    });
}

void AccountManager::logoutApple()
{
    m_appleLoggedIn = false;
    m_appleUserToken.clear();
    m_appleDeveloperToken.clear();
    m_appleNickname.clear();
    m_appleAvatar.clear();
    m_appleLoginMessage.clear();
    persistApple();
    emit appleLoginChanged();
}

void AccountManager::persistSpotify()
{
    SettingsFile s(m_configPath);
    s.setValue("Spotify", "cookie", m_spotifyCookie);
    s.setValue("Spotify", "token", m_spotifyToken);
    s.setValue("Spotify", "nickname", m_spotifyNickname);
    s.setValue("Spotify", "avatar", m_spotifyAvatar);
    s.sync();
    notifyCredentialsPersisted();
}

void AccountManager::persistApple()
{
    SettingsFile s(m_configPath);
    s.setValue("AppleMusic", "userToken", m_appleUserToken);
    s.setValue("AppleMusic", "developerToken", m_appleDeveloperToken);
    s.setValue("AppleMusic", "nickname", m_appleNickname);
    s.setValue("AppleMusic", "avatar", m_appleAvatar);
    s.sync();
    notifyCredentialsPersisted();
}

void AccountManager::loadSpotify()
{
    SettingsFile s(m_configPath);
    m_spotifyCookie = s.value("Spotify", "cookie").toString();
    m_spotifyToken = s.value("Spotify", "token").toString();
    m_spotifyNickname = s.value("Spotify", "nickname").toString();
    m_spotifyAvatar = s.value("Spotify", "avatar").toString();
    m_spotifyLoggedIn = !m_spotifyCookie.isEmpty() || !m_spotifyToken.isEmpty();
    if (m_spotifyLoggedIn && m_spotifyNickname.isEmpty()) m_spotifyNickname = "Spotify 用户";
    if (!m_spotifyCookie.isEmpty()) {
        if (!isUiClient())
            m_spotifyTokenTimer->start();
        if (!m_reloadingFromRemote && !isUiClient())
            QTimer::singleShot(0, this, &AccountManager::refreshSpotifyToken);
    } else {
        m_spotifyTokenTimer->stop();
    }
}

void AccountManager::loadApple()
{
    SettingsFile s(m_configPath);
    m_appleUserToken = s.value("AppleMusic", "userToken").toString();
    m_appleDeveloperToken = s.value("AppleMusic", "developerToken").toString();
    m_appleNickname = s.value("AppleMusic", "nickname").toString();
    m_appleAvatar = s.value("AppleMusic", "avatar").toString();
    m_appleLoggedIn = !m_appleUserToken.isEmpty() && !m_appleDeveloperToken.isEmpty();
    if (m_appleLoggedIn && m_appleNickname.isEmpty()) m_appleNickname = "Apple Music 用户";
}

void AccountManager::setBilibiliQr(int state, const QString &msg, const QString &qrText)
{
    m_bilibiliQrState = state;
    m_bilibiliQrMessage = msg;
    if (!qrText.isNull())
        m_bilibiliQrText = qrText;
    emit bilibiliQrChanged();
}

void AccountManager::startBilibiliQrLogin()
{
    m_bilibiliPollTimer->stop();
    m_bilibiliKey.clear();
    m_bilibiliQrText.clear();
    setBilibiliQr(QrWaiting, QStringLiteral("正在获取二维码…"));
    browserGet(QUrl("https://passport.bilibili.com/x/passport-login/web/qrcode/generate"),
               {}, {{"Referer", "https://www.bilibili.com/"}},
               [this](int, const QByteArray &body) {
                   const QJsonObject data = QJsonDocument::fromJson(body).object().value("data").toObject();
                   const QString key = data.value("qrcode_key").toString();
                   const QString url = data.value("url").toString();
                   if (key.isEmpty() || url.isEmpty()) {
                       setBilibiliQr(QrError, QStringLiteral("获取二维码失败"));
                       return;
                   }
                   m_bilibiliKey = key;
                   setBilibiliQr(QrWaiting, QStringLiteral("请使用哔哩哔哩 App 扫码"), url);
                   m_bilibiliPollTimer->start();
               });
}

void AccountManager::cancelBilibiliQrLogin()
{
    m_bilibiliPollTimer->stop();
    m_bilibiliKey.clear();
}

void AccountManager::pollBilibili()
{
    if (m_bilibiliKey.isEmpty())
        return;
    QNetworkRequest request(QUrl(QStringLiteral(
        "https://passport.bilibili.com/x/passport-login/web/qrcode/poll?qrcode_key=%1&source=main-fe-header")
        .arg(m_bilibiliKey)));
    request.setRawHeader("User-Agent", kUa);
    request.setRawHeader("Referer", "https://www.bilibili.com/");
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    request.setTransferTimeout(15000);
    QNetworkReply *reply = m_nam->get(request);
    connect(reply, &QNetworkReply::finished, this, [this, reply] { onBilibiliPoll(reply); });
}

void AccountManager::onBilibiliPoll(QNetworkReply *reply)
{
    reply->deleteLater();
    if (reply->error() != QNetworkReply::NoError) {
        m_bilibiliPollTimer->stop();
        setBilibiliQr(QrError, QStringLiteral("网络错误：%1").arg(reply->errorString()));
        return;
    }
    const QJsonObject data = QJsonDocument::fromJson(reply->readAll()).object().value("data").toObject();
    const int code = data.value("code").toInt();
    if (code == 0) {
        m_bilibiliPollTimer->stop();
        m_bilibiliKey.clear();
        QMap<QString, QString> cookies;
        const auto headers = reply->rawHeaderPairs();
        for (const auto &header : headers) {
            if (header.first.compare("Set-Cookie", Qt::CaseInsensitive) != 0)
                continue;
            const QByteArray line = header.second;
            const QByteArray pair = line.left(line.indexOf(';') < 0 ? line.size() : line.indexOf(';'));
            const QByteArray name = pair.left(pair.indexOf('='));
            if (name == "SESSDATA" || name == "bili_jct" || name == "DedeUserID"
                || name == "DedeUserID__ckMd5" || name == "sid")
                cookies.insert(QString::fromUtf8(name), QString::fromUtf8(pair));
        }
        // 部分端只在回调 url 里带回 DedeUserID / bili_jct
        const QUrlQuery query(QUrl(data.value("url").toString()).query());
        for (const char *key : {"SESSDATA", "bili_jct", "DedeUserID", "DedeUserID__ckMd5"}) {
            const QString name = QLatin1String(key);
            if (!cookies.contains(name) && query.hasQueryItem(name))
                cookies.insert(name, QStringLiteral("%1=%2").arg(name, query.queryItemValue(name)));
        }
        if (cookies.isEmpty()) {
            setBilibiliQr(QrError, QStringLiteral("登录成功但未取到 Cookie"));
            return;
        }
        setBilibiliQr(QrSuccess, QStringLiteral("登录成功"));
        validateBilibiliCookie(QStringList(cookies.values()).join(QStringLiteral("; ")));
        return;
    }
    switch (code) {
    case 86101: setBilibiliQr(QrWaiting, QStringLiteral("等待扫码…")); break;
    case 86090: setBilibiliQr(QrScanned, QStringLiteral("已扫码，请在手机上确认")); break;
    case 86038:
        m_bilibiliPollTimer->stop();
        m_bilibiliKey.clear();
        setBilibiliQr(QrExpired, QStringLiteral("二维码已过期，请重新获取"));
        break;
    default:
        m_bilibiliPollTimer->stop();
        setBilibiliQr(QrError, QStringLiteral("登录失败（%1）").arg(code));
        break;
    }
}

void AccountManager::validateBilibiliCookie(const QString &cookie)
{
    const QString text = cookie.trimmed();
    if (text.isEmpty())
        return;
    browserGet(QUrl("https://api.bilibili.com/x/web-interface/nav"), text.toUtf8(),
               {{"Referer", "https://www.bilibili.com/"}},
               [this, text](int, const QByteArray &body) {
                   const QJsonObject data = QJsonDocument::fromJson(body).object().value("data").toObject();
                   if (!data.value("isLogin").toBool()) {
                       m_bilibiliLoggedIn = false;
                       m_bilibiliNickname.clear();
                       m_bilibiliAvatar.clear();
                       setBilibiliQr(QrError, QStringLiteral("Cookie 无效或已过期"));
                       emit bilibiliLoginChanged();
                       return;
                   }
                   m_bilibiliCookie = text;
                   m_bilibiliLoggedIn = true;
                   m_bilibiliNickname = data.value("uname").toString();
                   m_bilibiliAvatar = data.value("face").toString();
                   persistBilibili();
                   setBilibiliQr(QrSuccess, QStringLiteral("登录成功"));
                   emit bilibiliLoginChanged();
               });
}

void AccountManager::loginBilibiliWithCookie(const QString &cookie)
{
    m_bilibiliPollTimer->stop();
    m_bilibiliKey.clear();
    if (cookie.trimmed().isEmpty()) {
        setBilibiliQr(QrError, QStringLiteral("请先粘贴 Cookie"));
        return;
    }
    setBilibiliQr(QrWaiting, QStringLiteral("正在验证 Cookie…"));
    validateBilibiliCookie(cookie);
}

void AccountManager::logoutBilibili()
{
    m_bilibiliPollTimer->stop();
    m_bilibiliKey.clear();
    m_bilibiliLoggedIn = false;
    m_bilibiliCookie.clear();
    m_bilibiliNickname.clear();
    m_bilibiliAvatar.clear();
    clearLoginSettings(QStringLiteral("Bilibili"));
    setBilibiliQr(QrWaiting, QStringLiteral("已退出登录"));
    emit bilibiliLoginChanged();
}

void AccountManager::persistBilibili()
{
    SettingsFile s(m_configPath);
    s.setValue("Bilibili", "cookie", m_bilibiliCookie);
    s.setValue("Bilibili", "nickname", m_bilibiliNickname);
    s.setValue("Bilibili", "avatar", m_bilibiliAvatar);
    s.sync();
    notifyCredentialsPersisted();
}

void AccountManager::loadBilibili()
{
    SettingsFile s(m_configPath);
    m_bilibiliCookie = s.value("Bilibili", "cookie").toString();
    m_bilibiliNickname = s.value("Bilibili", "nickname").toString();
    m_bilibiliAvatar = s.value("Bilibili", "avatar").toString();
    m_bilibiliLoggedIn = !m_bilibiliCookie.isEmpty();
    if (m_bilibiliLoggedIn && m_bilibiliNickname.isEmpty())
        m_bilibiliNickname = QStringLiteral("哔哩哔哩用户");
}

void AccountManager::loginQQWithCookie(const QString &cookie)
{
    const QString text = cookie.trimmed();
    const QString uin = QQMusicApi::uinOf(text);
    if (text.isEmpty() || uin.isEmpty()
        || (!text.contains("qqmusic_key") && !text.contains("qm_keyst"))) {
        m_qqLoginMessage = QStringLiteral("Cookie 需要包含 uin 和 qqmusic_key");
        emit qqLoginChanged();
        return;
    }
    m_qqCookie = text;
    m_qqUin = uin;
    m_qqLoggedIn = true;
    if (m_qqNickname.isEmpty())
        m_qqNickname = QStringLiteral("QQ 音乐用户");
    m_qqLoginMessage = QStringLiteral("已保存 QQ 音乐登录态");
    persistQQ();
    emit qqLoginChanged();
    validateQQCookie(text);
}

void AccountManager::postQQCgi(const QJsonObject &body,
                               std::function<void(const QJsonObject &)> done)
{
    ApiHttp::postJson(m_nam, this, QUrl("https://u.y.qq.com/cgi-bin/musicu.fcg"),
                      QJsonDocument(body).toJson(QJsonDocument::Compact), kUa,
                      "https://y.qq.com/", m_qqCookie.toUtf8(), std::move(done));
}

void AccountManager::requestQQSmsCode(const QString &phone)
{
    const QString number = phone.trimmed();
    if (number.isEmpty()) {
        m_qqLoginMessage = QStringLiteral("请输入手机号");
        emit qqLoginChanged();
        return;
    }
    m_qqLoginMessage = QStringLiteral("正在发送验证码…");
    emit qqLoginChanged();

    const QJsonObject body{
        {"comm", QJsonObject{{"ct", 24}, {"cv", 0}, {"format", "json"},
                             {"tmeLoginMethod", 3}, {"tmeLoginType", 0}}},
        {"req", QJsonObject{{"module", "music.login.LoginServer"},
                            {"method", "SendPhoneAuthCode"},
                            {"param", QJsonObject{{"tmeAppid", "qqmusic"},
                                                  {"areaCode", "86"},
                                                  {"phoneNo", number}}}}}};
    postQQCgi(body, [this](const QJsonObject &json) {
        const QJsonObject req = json.value("req").toObject();
        const int code = req.value("code").toInt();
        m_qqLoginMessage = code == 0 ? QStringLiteral("验证码已发送，请查收短信")
                                     : QStringLiteral("验证码发送失败（%1）").arg(code);
        emit qqLoginChanged();
    });
}

void AccountManager::loginQQWithCode(const QString &phone, const QString &code)
{
    const QString number = phone.trimmed();
    const QString sms = code.trimmed();
    if (number.isEmpty() || sms.isEmpty()) {
        m_qqLoginMessage = QStringLiteral("请输入手机号和验证码");
        emit qqLoginChanged();
        return;
    }
    m_qqLoginMessage = QStringLiteral("正在登录…");
    emit qqLoginChanged();

    const QJsonObject body{
        {"comm", QJsonObject{{"ct", 24}, {"cv", 0}, {"format", "json"},
                             {"tmeLoginMethod", 3}, {"tmeLoginType", 0}}},
        {"req", QJsonObject{{"module", "music.login.LoginServer"},
                            {"method", "Login"},
                            {"param", QJsonObject{{"code", sms},
                                                  {"loginMode", 1},
                                                  {"phoneNo", number}}}}}};
    postQQCgi(body, [this](const QJsonObject &json) {
        const QJsonObject req = json.value("req").toObject();
        finishQQLogin(req.value("data").toObject());
    });
}

void AccountManager::finishQQLogin(const QJsonObject &data)
{
    const QString musicid = QString::number(data.value("musicid").toVariant().toLongLong());
    const QString key = data.value("musickey").toString();
    if (musicid.isEmpty() || key.isEmpty()) {
        m_qqLoginMessage = QStringLiteral("登录失败，请重试");
        emit qqLoginChanged();
        return;
    }
    m_qqCookie = QStringLiteral("uin=%1; qqmusic_key=%2").arg(musicid, key);
    m_qqUin = musicid;
    m_qqEuIn = data.value("encryptUin").toString();
    const QString nick = data.value("nick").toString();
    if (!nick.isEmpty())
        m_qqNickname = nick;
    if (m_qqNickname.isEmpty())
        m_qqNickname = QStringLiteral("QQ 音乐用户");
    m_qqAvatar = data.value("avatarUrl").toString();
    m_qqLoggedIn = true;
    m_qqLoginMessage = QStringLiteral("已保存 QQ 音乐登录态");
    persistQQ();
    emit qqLoginChanged();
    validateQQCookie(m_qqCookie);
}

void AccountManager::validateQQCookie(const QString &cookie)
{
    if (m_qqUin.isEmpty())
        return;
    const QJsonObject body{
        {"comm", QJsonObject{{"ct", 24}, {"cv", 0}, {"uin", m_qqUin}}},
        {"req", QJsonObject{{"module", "music.UserInfo.userInfo"},
                            {"method", "GetUserInfo"},
                            {"param", QJsonObject{{"uin", m_qqUin}}}}}};
    postQQCgi(body, [this](const QJsonObject &json) {
        const QJsonObject req = json.value("req").toObject();
        if (json.value("code").toInt() != 0 || req.value("code").toInt() != 0)
            return;
        const QJsonObject data = req.value("data").toObject();
        const QString nick = data.value("nick").toString(data.value("nickname").toString());
        const QString avatar = data.value("headpic").toString(data.value("avatar").toString());
        if (!nick.isEmpty())
            m_qqNickname = nick;
        if (!avatar.isEmpty())
            m_qqAvatar = avatar;
        if (m_qqLoggedIn) {
            m_qqLoginMessage = QStringLiteral("QQ 音乐已登录");
            persistQQ();
            emit qqLoginChanged();
        }
    });
}

void AccountManager::logoutQQ()
{
    m_qqLoggedIn = false;
    m_qqCookie.clear();
    m_qqNickname.clear();
    m_qqAvatar.clear();
    m_qqUin.clear();
    m_qqLoginMessage = QStringLiteral("已退出登录");
    clearLoginSettings(QStringLiteral("QQMusic"));
    emit qqLoginChanged();
}

void AccountManager::persistQQ()
{
    SettingsFile s(m_configPath);
    s.setValue("QQMusic", "cookie", m_qqCookie);
    s.setValue("QQMusic", "nickname", m_qqNickname);
    s.setValue("QQMusic", "avatar", m_qqAvatar);
    s.setValue("QQMusic", "uin", m_qqUin);
    s.setValue("QQMusic", "euin", m_qqEuIn);
    s.sync();
    notifyCredentialsPersisted();
}

void AccountManager::loadQQ()
{
    SettingsFile s(m_configPath);
    m_qqCookie = s.value("QQMusic", "cookie").toString();
    m_qqNickname = s.value("QQMusic", "nickname").toString();
    m_qqAvatar = s.value("QQMusic", "avatar").toString();
    m_qqUin = s.value("QQMusic", "uin").toString();
    m_qqEuIn = s.value("QQMusic", "euin").toString();
    if (m_qqUin.isEmpty())
        m_qqUin = QQMusicApi::uinOf(m_qqCookie);
    m_qqLoggedIn = !m_qqCookie.isEmpty() && !m_qqUin.isEmpty();
    if (m_qqLoggedIn && m_qqNickname.isEmpty())
        m_qqNickname = QStringLiteral("QQ 音乐用户");
}

void AccountManager::loadPersisted()
{
    loadNetease();
    loadKugou();
    loadSpotify();
    loadApple();
    loadBilibili();
    loadQQ();
    qInfo().noquote() << QStringLiteral("[account] 恢复登录态 网易云:%1 酷狗:%2 哔哩:%3 QQ:%4 Spotify:%5")
                             .arg(m_neteaseLoggedIn ? QStringLiteral("是") : QStringLiteral("否"))
                             .arg(m_kugouLoggedIn ? QStringLiteral("是") : QStringLiteral("否"))
                             .arg(m_bilibiliLoggedIn ? QStringLiteral("是") : QStringLiteral("否"))
                             .arg(m_qqLoggedIn ? QStringLiteral("是") : QStringLiteral("否"))
                             .arg(m_spotifyLoggedIn ? QStringLiteral("是") : QStringLiteral("否"));
}

void AccountManager::reloadFromDisk()
{
    const QScopedValueRollback<bool> guard(m_reloadingFromRemote, true);
    loadPersisted();
    emit neteaseLoginChanged();
    emit kugouLoginChanged();
    emit spotifyLoginChanged();
    emit appleLoginChanged();
    emit bilibiliLoginChanged();
    emit qqLoginChanged();
}

// 浏览器登录 Cookie 回填（内嵌 WebView 登录完成后调用）

void AccountManager::setNeteaseBrowserCookie(const QString &cookie, const QString &nickname,
                                             const QString &avatar)
{
    if (cookie.trimmed().isEmpty())
        return;
    m_neteaseCookie = mergeNeteaseIdentity(cookie.trimmed());
    m_api->set_cookie(m_neteaseCookie);
    m_neteaseNickname = nickname.trimmed().isEmpty() ? QStringLiteral("网易云音乐用户")
                                                     : nickname.trimmed();
    m_neteaseAvatar = avatar.trimmed();
    m_neteaseLoggedIn = true;

    writeNeteaseCookiesToJar(m_neteaseCookie);
    persistNetease();
    emit neteaseLoginChanged();
    emit message(QStringLiteral("网易云账号登录成功"), 1);
}

void AccountManager::setKugouBrowserCookie(const QString &cookie, const QString &nickname,
                                           const QString &avatar)
{
    if (cookie.trimmed().isEmpty())
        return;
    m_kugouCookie = cookie.trimmed();
    ensureKugouDevice();
    m_kugouNickname = nickname.trimmed().isEmpty() ? QStringLiteral("酷狗音乐用户")
                                                   : nickname.trimmed();
    m_kugouAvatar = avatar.trimmed();
    m_kugouLoggedIn = true;

    persistKugou();
    emit kugouLoginChanged();
    emit message(QStringLiteral("酷狗账号登录成功"), 1);
}

void AccountManager::setNeteaseQr(int state, const QString &msg, const QString &qrText)
{
    if (!qrText.isNull())
        m_neteaseQrText = qrText;
    m_neteaseQrState = state;
    m_neteaseQrMessage = msg;
    emit neteaseQrChanged();
}

void AccountManager::setKugouQr(int state, const QString &msg, const QString &qrText)
{
    if (!qrText.isNull())
        m_kugouQrText = qrText;
    m_kugouQrState = state;
    m_kugouQrMessage = msg;
    emit kugouQrChanged();
}
