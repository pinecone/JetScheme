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
  (let ((tile (flat "FLOOR4_8")))
    (let rows ((row 0))
      (when (< row 200)
        (let columns ((column 0))
          (when (< column 320)
            (setf! framebuffer (+ (* row 320) column) (ref tile (+ (* (modulo row 64) 64) (modulo column 64))))
            (columns (+ column 1))))
        (rows (+ row 1)))))
  (draw-text! framebuffer episode-text (min count (string-length episode-text)) 10 10))

(define (make-finale show-art!)
  (let ((clock 0) (end (+ (* (string-length episode-text) 3) 250)))
    (lambda (use? attack?)
      (set! clock (+ clock 1))
      (cond ((= clock (+ end 1)) (show-art!) (wi-patch! "HELP2" 0 0))
            ((or (= clock 1) (and (<= clock end) (>= clock 10) (= (modulo (- clock 10) 3) 0)))
             (draw-finale! (quotient (- clock 10) 3))))
      #f)))
