(define map-titles
  '#("E1M1: Hangar" "E1M2: Nuclear Plant" "E1M3: Toxin Refinery"
     "E1M4: Command Control" "E1M5: Phobos Lab" "E1M6: Central Processing"
     "E1M7: Computer Station" "E1M8: Phobos Anomaly" "E1M9: Military Base"))

(define show-messages? #t)
(define option-message? #f)
(define message-protected? #f)
(define pending-message #f)
(define hud-message #f)
(define message-tics 0)

(define (reset-messages!)
  (set! option-message? #f)
  (set! message-protected? #f)
  (set! pending-message #f)
  (set! hud-message #f)
  (set! message-tics 0))

(define (message! text) (set! pending-message text))

(define (option-message! text)
  (set! option-message? #t)
  (set! pending-message text))

(define (tick-messages!)
  (when (> message-tics 0)
    (set! message-tics (- message-tics 1))
    (when (= message-tics 0) (set! hud-message #f) (set! message-protected? #f)))
  (when (and pending-message (or option-message? (and show-messages? (not message-protected?))))
    (set! hud-message pending-message)
    (set! pending-message #f)
    (set! message-protected? option-message?)
    (set! option-message? #f)
    (set! message-tics 140)))

(define (font-patch code)
  (and (>= code 33) (<= code 95) (status-patch (string-append "STCFN0" (number->string code)))))

(define (draw-text! screen text count x y)
  (let loop ((index 0) (left x) (top y))
    (when (< index count)
      (let* ((code (char->integer (char-upcase (string-ref text index)))) (patch (font-patch code)))
        (cond ((= code 10) (loop (+ index 1) x (+ top 11)))
              ((not patch) (loop (+ index 1) (+ left 4) top))
              ((<= (+ left (u16 patch 0)) screen-width)
               (draw-patch! screen left top patch)
               (loop (+ index 1) (+ left (u16 patch 0)) top)))))))

(define (draw-hud! screen map-number)
  (when hud-message (draw-text! screen hud-message (string-length hud-message) 0 0))
  (when map-number
    (let ((title (ref map-titles (- map-number 1))))
      (draw-text! screen title (string-length title) 0 (- 167 (u16 (font-patch 33) 2))))))
