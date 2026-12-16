#pragma once

#include <QtNetwork/QSslCertificate>
#include <QtNetwork/QSslKey>

/// 生成带主机名和本机地址 SAN 的 TLS 证书和配套私钥。
[[nodiscard]] bool generateSelfSignedCertificate(QSslCertificate& certificate, QSslKey& privateKey);
