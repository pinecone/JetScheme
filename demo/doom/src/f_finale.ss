(define episode-text
  (string-append
    "Once you beat the big badasses and\n"
    "clean out the moon base you're supposed\n"
    "to win, aren't you? Aren't you? Where's\n"
    "your fat reward and ticket home? What\n"
    "the hell is this? It's not supposed to\n"
    "end this way!\n\n"
    "It stinks like rotten meat, but looks\n"
    "like the lost Deimos base.  Looks like\n"
    "you're stuck on The Shores of Hell.\n"
    "The only way out is through.\n\n"
    "To continue the DOOM experience, play\n"
    "The Shores of Hell and its amazing\n"
    "sequel, Inferno!\n"))

(define (draw-finale! count)
  (tile-background! framebuffer (flat "FLOOR4_8") 0 screen-height)
  (draw-text! framebuffer episode-text (min count (string-length episode-text)) (ui-x 10) 10))

(define (make-finale show-art!)
  (let ((clock 0) (end (+ (* (string-length episode-text) 3) 250)) (width 0))
    (lambda (use? attack?)
      (set! clock (+ clock 1))
      (cond ((= clock (+ end 1)) (show-art!) (draw-page! framebuffer (status-patch "HELP2")))
            ((and (<= clock end) (or (not (= width screen-width))
                                    (and (>= clock 10) (= (modulo (- clock 10) 3) 0))))
             (set! width screen-width)
             (draw-finale! (quotient (- clock 10) 3))))
      #f)))
