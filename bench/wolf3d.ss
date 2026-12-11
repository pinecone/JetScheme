(define (bench-dir path)
  (let loop ((index (- (string-length path) 1)))
    (cond
      ((< index 0) "")
      ((char=? (string-ref path index) #\/) (substring path 0 (+ index 1)))
      (else (loop (- index 1))))))

(define argv
  (vector "--play-demo"
          (string-append (bench-dir ($file)) "../demo/wolf3d/wolf-bench.demo")
          "--headless"))

(include "../demo/wolf3d/src/wolf3d.ss")
