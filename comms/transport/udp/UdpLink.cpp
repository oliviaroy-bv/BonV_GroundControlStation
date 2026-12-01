#include "UdpLink.h"

#include <QHostInfo>
#include <QNetworkDatagram>

UdpLink::UdpLink(QObject *parent, Mode mode)
    : ILink(parent)
    , socket(new QUdpSocket(this))
    , mode(mode)
{
    connect(socket, &QUdpSocket::readyRead, this, &ILink::readyRead);
}

bool UdpLink::connectLink(const QString &host, int port, int timeoutMs)
{
    Q_UNUSED(timeoutMs)

    if (connectedState) {
        disconnectLink();
    }

    if (pendingLookupId != -1) {
        QHostInfo::abortHostLookup(pendingLookupId);
        pendingLookupId = -1;
    }

    if (mode == Listen) {
        if (port < 1 || port > 65535 || !socket->bind(QHostAddress::Any, quint16(port), QUdpSocket::DontShareAddress))
            return false;
        connectedState = true;
        emit connected();
        return true;
    }

    QHostAddress parsedAddress;
    if (parsedAddress.setAddress(host)) {
        connectResolvedAddress(parsedAddress, port);
        return true;
    }

    pendingLookupId = QHostInfo::lookupHost(host, this, [this, port](const QHostInfo &hostInfo) {
        pendingLookupId = -1;
        if (hostInfo.error() != QHostInfo::NoError || hostInfo.addresses().isEmpty()) {
            emit disconnected();
            return;
        }

        connectResolvedAddress(hostInfo.addresses().first(), port);
    });
    return true;
}

void UdpLink::disconnectLink()
{
    if (!connectedState) {
        if (pendingLookupId != -1) {
            QHostInfo::abortHostLookup(pendingLookupId);
            pendingLookupId = -1;
            emit disconnected();
        }
        return;
    }

    if (mode == Listen) {
        socket->close();
        peerAddress.clear();
        peerPort = 0;
    } else {
        socket->disconnectFromHost();
    }
    connectedState = false;
    emit disconnected();
}

QByteArray UdpLink::readAll()
{
    QByteArray data;

    while (socket->hasPendingDatagrams()) {
        if (mode == Listen) {
            const auto datagram = socket->receiveDatagram();
            if (!datagram.isValid() || datagram.data().isEmpty() || datagram.senderPort() <= 0)
                continue;
            // Keep one remote endpoint for this listener session.
            if (peerPort == 0) {
                peerAddress = datagram.senderAddress();
                peerPort = quint16(datagram.senderPort());
            }
            if (datagram.senderAddress() == peerAddress && datagram.senderPort() == peerPort)
                data.append(datagram.data());
            continue;
        }
        QByteArray datagram;
        datagram.resize(static_cast<int>(socket->pendingDatagramSize()));
        socket->readDatagram(datagram.data(), datagram.size());
        data.append(datagram);
    }

    return data;
}

qint64 UdpLink::writeData(const char *data, qint64 size)
{
    if (!connectedState) {
        return -1;
    }

    if (mode == Listen)
        return peerPort ? socket->writeDatagram(data, size, peerAddress, peerPort) : -1;
    return socket->write(data, size);
}

bool UdpLink::flush()
{
    return socket->flush();
}

bool UdpLink::isConnected() const
{
    return connectedState;
}

QString UdpLink::errorString() const
{
    return socket->errorString();
}

void UdpLink::connectResolvedAddress(const QHostAddress &address, int port)
{
    peerAddress = address;
    peerPort = static_cast<quint16>(port);
    socket->connectToHost(peerAddress, peerPort);

    connectedState = true;
    emit connected();
}
