;; Conditionals

;; Basic if
($check (= 1 (if #t 1 2)))
($check (= 2 (if #f 1 2)))

;; Truthy values -- everything except #f is true
($check (= 1 (if 0 1 2)))
($check (= 1 (if "" 1 2)))
($check (= 1 (if '() 1 2)))
($check (= 1 (if 42 1 2)))

;; Nested if
($check (= 3 (if #t (if #f 1 3) 2)))
($check (eq? 'c (if #f 'a (if #f 'b 'c))))

;; If in tail position
(define (abs-val x)
  (if (< x 0) (- x) x))
($check (= 5 (abs-val -5)))
($check (= 5 (abs-val 5)))
($check (= 0 (abs-val 0)))

;; Tail calls in if branches (was a bug in the old compiler)
(define (even? n)
  (if (= n 0) #t
      (odd? (- n 1))))
(define (odd? n)
  (if (= n 0) #f
      (even? (- n 1))))
($check (even? 1000))
($check (odd? 999))
($check (not (even? 999)))
($check (not (odd? 1000)))

;; cond: clause bodies must run every expression in order, returning the last.

;; Single-expression clauses (the easy case).
($check (= 1 (cond ((= 1 1) 1) (else 2))))
($check (= 2 (cond ((= 1 2) 1) (else 2))))
($check (= 3 (cond ((= 1 2) 1) ((= 3 3) 3) (else 2))))

;; Multi-expression clause bodies: side effects must fire AND last value wins.
(define x 0)
(cond ((= 1 1) (set! x (+ x 10)) (set! x (+ x 1))) (else (set! x -1)))
($check (= 11 x))

;; Else branch with multiple expressions.
(set! x 0)
(cond ((= 1 2) (set! x 99)) (else (set! x (+ x 5)) (set! x (+ x 3))))
($check (= 8 x))

;; Last expression in clause is the cond's value, even with prior side effects.
(set! x 0)
($check (= 7 (cond ((= 1 1) (set! x 99) (+ 3 4)) (else 0))))
($check (= 99 x))

;; Side effects in non-matching clauses must NOT fire.
(set! x 0)
(cond ((= 1 2) (set! x 1) (set! x 2))
      ((= 1 1) (set! x 100))
      (else (set! x 999)))
($check (= 100 x))

;; Multi-expression clause inside a function (lambda body) -- the common
;; "small state machine" pattern.
(define counter 0)
(define (bump n)
  (cond ((> n 0) (set! counter (+ counter n)) (set! counter (* counter 2)) counter)
        (else counter)))
($check (= 6 (bump 3)))    ; (0+3)*2 = 6
($check (= 18 (bump 3)))   ; (6+3)*2 = 18
($check (= 18 (bump 0)))   ; no change

;; Short-circuit and/or/not/if in test position
(define (test-and a b)
  (if (and (= a 1) (< b 10)) 'yes 'no))
($check (eq? 'yes (test-and 1 5)))
($check (eq? 'no (test-and 2 5)))
($check (eq? 'no (test-and 1 10)))

(define (test-or a b)
  (if (or (= a 0) (= b 1)) 'yes 'no))
($check (eq? 'yes (test-or 0 9)))
($check (eq? 'yes (test-or 9 1)))
($check (eq? 'no (test-or 9 9)))

(define (test-not a)
  (if (not (= a 0)) 'nonzero 'zero))
($check (eq? 'zero (test-not 0)))
($check (eq? 'nonzero (test-not 7)))

(define (test-nested a b c)
  (if (or (and (= a 1) (= b 2)) (not (= c 3))) 'yes 'no))
($check (eq? 'yes (test-nested 1 2 3)))
($check (eq? 'yes (test-nested 0 0 4)))
($check (eq? 'no (test-nested 1 9 3)))
($check (eq? 'no (test-nested 9 2 3)))

(define (test-not-and a b)
  (if (not (and (= a 1) (= b 2))) 'yes 'no))
($check (eq? 'no (test-not-and 1 2)))
($check (eq? 'yes (test-not-and 1 3)))
($check (eq? 'yes (test-not-and 0 2)))

(define (test-not-or a b)
  (if (not (or (= a 1) (= b 2))) 'yes 'no))
($check (eq? 'no (test-not-or 1 9)))
($check (eq? 'no (test-not-or 9 2)))
($check (eq? 'yes (test-not-or 9 9)))

;; General if and one-armed when in test position (void is truthy)
(define (test-if-in-test sel a b)
  (if (if sel (= a 1) (= b 2)) 'yes 'no))
($check (eq? 'yes (test-if-in-test #t 1 9)))
($check (eq? 'no (test-if-in-test #t 9 2)))
($check (eq? 'yes (test-if-in-test #f 9 2)))
($check (eq? 'no (test-if-in-test #f 1 9)))

(define trace '())
(define (record tag val)
  (set! trace (cons tag trace))
  val)

;; Short-circuit side effects in test position
(set! trace '())
($check (eq? 'no (if (and (record 'a #f) (record 'b #t)) 'yes 'no)))
($check (equal? '(a) trace))

(set! trace '())
($check (eq? 'yes (if (or (record 'a 42) (record 'b #f)) 'yes 'no)))
($check (equal? '(a) trace))

(set! trace '())
($check (eq? 'yes (if (or (and (record 'a #t) (record 'b #f)) (record 'c 7)) 'yes 'no)))
($check (equal? '(c b a) trace))

(set! trace '())
($check (eq? 'yes (if (when (record 'a #f) (record 'b #f)) 'yes 'no)))
($check (equal? '(a) trace))

;; Value-position or/and must still return the actual operand value
($check (= 42 (or 42 99)))
($check (= 99 (or #f 99)))
($check (= 99 (and 42 99)))
($check (eq? #f (and #f 99)))

;; Statement-position (effect-context) if/when/unless
(define (effect-test flag)
  (let ((acc 0))
    (when flag
      (set! acc (+ acc 10)))
    (unless flag
      (set! acc (+ acc 20)))
    (if flag
        (set! acc (+ acc 1))
        (set! acc (+ acc 2)))
    (if flag (set! acc (+ acc 100)) #f)
    acc))
($check (= 111 (effect-test #t)))
($check (= 22 (effect-test #f)))

(displayn "cond ok")
