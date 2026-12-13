(define dos:frame-loop (%prim "dos:frame-loop"))
(define dos:output-width (%prim "dos:output-width"))
(define dos:output-height (%prim "dos:output-height"))
(define dos:set-framebuffer-size (%prim "dos:set-framebuffer-size"))
(define dos:display-framebuffer (%prim "dos:display-framebuffer"))
(define dos:set-palette (%prim "dos:set-palette"))
(define dos:key-down? (%prim "dos:key-down?"))
;; Oldest #(down key) or #(up key) for a key named by dos:key-down?, or #f.
;; Includes repeats and releases on focus loss. Unread events expire on frame return.
(define dos:dequeue-key-event (%prim "dos:dequeue-key-event"))
(define dos:get-mouse-motion-x (%prim "dos:get-mouse-motion-x"))
(define dos:get-mouse-motion-y (%prim "dos:get-mouse-motion-y"))
(define dos:mouse-button-down? (%prim "dos:mouse-button-down?"))
;; Oldest #(down button) or #(up button) for left, right or middle, or #f.
;; Focus loss releases held buttons. Unread events expire on frame return.
;; Polling held state and reading motion do not consume button events.
(define dos:dequeue-mouse-event (%prim "dos:dequeue-mouse-event"))
(define dos:play-sound (%prim "dos:play-sound"))
(define dos:stop-sound (%prim "dos:stop-sound"))
(define dos:adlib-reset (%prim "dos:adlib-reset"))
(define dos:adlib-write (%prim "dos:adlib-write"))
(define dos:set-sound-attenuation (%prim "dos:set-sound-attenuation"))
(define dos:sound-playing? (%prim "dos:sound-playing?"))
(define dos:set-window-title (%prim "dos:set-window-title"))
(define dos:request-quit (%prim "dos:request-quit"))
