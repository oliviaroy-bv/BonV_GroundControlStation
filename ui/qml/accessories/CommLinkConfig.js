.pragma library

// Values of Mavlink::ConnectionState.
var disconnected = 0
var awaitingHeartbeat = 1
var connected = 2

function configuration(link) {
    return { name: link.name, address: link.address, protocol: link.protocol || "UDP", baudRate: link.baudRate || 57600 }
}

function parse(link) {
    if (!link || typeof link.address !== "string" || !link.address.length)
        return null
    var protocol = (link.protocol || "UDP").trim().toUpperCase()
    if (protocol === "SERIAL")
        return { protocol: protocol, host: link.address, port: 0, baudRate: Number(link.baudRate || 57600) }

    if (protocol === "UDP LISTEN") {
        var listenPort = udpPort(link.address)
        return listenPort ? { protocol: protocol, host: "", port: listenPort, baudRate: 0 } : null
    }

    var schemeEnd = link.address.indexOf("://")
    var address = schemeEnd < 0 ? link.address : link.address.slice(schemeEnd + 3)
    var separator = address.lastIndexOf(":")
    var portText = address.slice(separator + 1)
    var port = protocol === "UDP" ? udpPort(portText) : parseInt(portText, 10)
    if (separator <= 0 || isNaN(port) || (protocol === "UDP" && !port))
        return null
    return { protocol: protocol, host: address.slice(0, separator), port: port, baudRate: 0 }
}

function udpPort(text) {
    var port = Number(text)
    return /^[0-9]+$/.test(text) && port >= 1 && port <= 65535 ? port : 0
}

function key(link) {
    var endpoint = parse(link)
    if (!endpoint)
        return ""
    var port = endpoint.protocol === "SERIAL" ? endpoint.baudRate : endpoint.port
    return endpoint.protocol + ":" + endpoint.host + ":" + port
}

function state(link, mavlink) {
    if (!mavlink || !mavlink.diagnosticEndpoint || mavlink.diagnosticEndpoint !== key(link))
        return disconnected
    return mavlink.connectionState
}
