;; The tail can change during a tic. New thinkers run in that same pass;
;; removing one clears its action until the traversal reaches it again.
(define (make-thinkers)
  (let ((head (vector #f #f))) (vector head head)))

(define (add-thinker! level action)
  (let* ((queue (ref level 14)) (node (vector action #f #f)))
    (setf! (ref queue 1) 1 node)
    (setf! queue 1 node)
    node))

;; Saveable actions keep their live record on the same node as the tick.
(define (add-special! level action record)
  (let ((node (add-thinker! level action)))
    (setf! node 2 record)
    node))

(define (each-thinker level visit!)
  (let walk ((node (ref (ref (ref level 14) 0) 1)))
    (when node
      (when (ref node 0) (visit! (ref node 0) (ref node 2)))
      (walk (ref node 1)))))

(define (remove-thinker! node) (setf! node 0 #f))

(define (run-thinkers! level move! tick-object!)
  (let ((queue (ref level 14)))
    (let walk ((previous (ref queue 0)))
      (let ((node (ref previous 1)))
        (when node
          (let ((action (ref node 0)))
            (if action
                (begin
                  (cond ((eq? action 'player) (move!))
                        ((procedure? action) (action))
                        (else (tick-object! action)))
                  (walk node))
                (begin
                  (setf! previous 1 (ref node 1))
                  (when (eq? node (ref queue 1)) (setf! queue 1 previous))
                  (walk previous)))))))))
