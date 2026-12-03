#pragma once

// What QML loads by address (an Image's source, an <img> in rich text) goes through the engine's one network access manager. Fugue loads nothing
// from QML over the network: its downloads are C++, and a web address is opened in the system's browser. But a string from a template, a
// catalog, a pack or a workflow file may reach an item that reads markup (the text of a Button, a ToolTip or a MenuItem is drawn by Qt's own
// Text, whose default format guesses), and an `<img src="https://…">` in it would fetch that address, telling its owner who looked. The manager
// installed here refuses every address that is not local (`file:`, `data:`, `qrc:`) with an error reply and no connection.

class QQmlEngine;

namespace fugue {

void useLocalOnlyNetwork(QQmlEngine &engine);

} // namespace fugue
