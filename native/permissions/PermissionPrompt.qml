import QtQuick 2.6

Item {
    Loader {
        source: "file:///usr/share/lipstick-appsupport-ui/PermissionQueryWindow.qml"
        onLoaded: {
            // PermissionQueryWindow reply codes:
            //   0 = replyGrantedAlways, 4 = replyGrantedOnce,
            //   2 = replyDenied, 3 = replyDeniedDoNotAsk, -1 = replyCanceled
            item.done.connect(function(uuid, result) {
                if (result === 0 || result === 1) {
                    decision.finishResult(0)
                } else if (result === 4) {
                    decision.finishResult(4)
                } else if (result === 2 || result === 3) {
                    decision.finishResult(1)
                } else {
                    decision.finishResult(5)
                }
            })
            // buttonAllow (1) | buttonAllowOnce (32) | buttonDeny (8) = 41
            item.init("saildroid", 41, requestIcon, requestApplication,
                      requestDescription, ["始终允许", "", "", "拒绝", "", "仅本次允许"])
        }
        onStatusChanged: if (status === Loader.Error) decision.finishResult(2)
    }
    Timer { interval: 60000; running: true; onTriggered: decision.finishResult(5) }
}
