// One-click copy for the docs page's command blocks. The page reads the same
// without it: each block stays selectable, this only adds a Copy button.
(function () {
  "use strict";
  var status = document.createElement("p");
  status.className = "visually-hidden";
  status.setAttribute("role", "status");
  document.body.appendChild(status);

  function selectText(node) {
    var range = document.createRange();
    range.selectNodeContents(node);
    var selection = window.getSelection();
    selection.removeAllRanges();
    selection.addRange(range);
  }

  function fallbackCopy(node) {
    selectText(node);
    try {
      return document.execCommand("copy");
    } catch (e) {
      return false;
    }
  }

  function copy(node) {
    var text = node.textContent;
    if (navigator.clipboard && window.isSecureContext) {
      return navigator.clipboard.writeText(text).then(
        function () { return true; },
        function () { return fallbackCopy(node); }
      );
    }
    return Promise.resolve(fallbackCopy(node));
  }

  document.querySelectorAll(".docs pre > code").forEach(function (code) {
    var pre = code.parentNode;
    var block = document.createElement("div");
    block.className = "code-block";
    pre.parentNode.insertBefore(block, pre);
    block.appendChild(pre);

    var button = document.createElement("button");
    button.type = "button";
    button.className = "copy-btn";
    button.textContent = "Copy";
    var name = pre.getAttribute("aria-label");
    button.setAttribute("aria-label", name ? "Copy: " + name : "Copy commands");
    block.appendChild(button);

    var timer;
    button.addEventListener("click", function () {
      copy(code).then(function (ok) {
        button.textContent = ok ? "Copied" : "Press Ctrl+C";
        status.textContent = ok ? "Copied to the clipboard." : "Selected; press Ctrl+C to copy.";
        clearTimeout(timer);
        timer = setTimeout(function () {
          button.textContent = "Copy";
          status.textContent = "";
        }, 2000);
      });
    });
  });
})();
