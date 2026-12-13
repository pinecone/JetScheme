(define dos:frame-loop (%prim "dos:frame-loop"))
(define dos:output-width (%prim "dos:output-width"))
(define dos:output-height (%prim "dos:output-height"))
(define dos:set-framebuffer-size (%prim "dos:set-framebuffer-size"))
(define dos:display-framebuffer (%prim "dos:display-framebuffer"))
;; Top row first, four bytes per pixel (R G B A). Presentation is opaque.
(define dos:display-framebuffer-rgba (%prim "dos:display-framebuffer-rgba"))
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
;; One signed 16-bit little-endian stereo stream, independent of digi and pc.
;; (dos:pcm-open hertz capacity) returns #f if the stream is unavailable.
;; (dos:pcm-write bytes start count) copies as many frames as fit and returns
;; the number copied. Capacity, start, count and queued are all in frames.
(define dos:pcm-open (%prim "dos:pcm-open"))
(define dos:pcm-write (%prim "dos:pcm-write"))
(define dos:pcm-queued (%prim "dos:pcm-queued"))
(define dos:pcm-clear (%prim "dos:pcm-clear"))
(define dos:pcm-close (%prim "dos:pcm-close"))

;; (dos:midi-open bytes) loads a trusted SF2 bank and returns #f if unavailable.
;; (dos:midi-write status data1 data2) sends one channel message immediately.
;; Supply zero for unused data. TinySoundFont ignores pressure and unsupported controls.
(define dos:midi-open (%prim "dos:midi-open"))
(define dos:midi-write (%prim "dos:midi-write"))
(define dos:midi-close (%prim "dos:midi-close"))

(define dos:adlib-reset (%prim "dos:adlib-reset"))
(define dos:adlib-write (%prim "dos:adlib-write"))
(define dos:set-sound-attenuation (%prim "dos:set-sound-attenuation"))
(define dos:sound-playing? (%prim "dos:sound-playing?"))
(define dos:set-window-title (%prim "dos:set-window-title"))
(define dos:request-quit (%prim "dos:request-quit"))
