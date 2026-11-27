import QtQuick 2.6

Item {
    Loader {
        source: "file:///usr/share/lipstick-appsupport-ui/PermissionQueryWindow.qml"
        onLoaded: {
            item.done.connect(function(uuid, result) { decision.finish(result === 0) })
            item.init("saildroid", 9, "", requestApplication,
                      requestDescription, ["允许", "", "", "拒绝"])
        }
        onStatusChanged: if (status === Loader.Error) decision.finish(false)
    }
    Timer { interval: 60000; running: true; onTriggered: decision.finish(false) }
}
