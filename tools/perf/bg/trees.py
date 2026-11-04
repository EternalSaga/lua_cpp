N = 16
class Tree:
    __slots__ = ("left", "right")
    def __init__(self, left=None):
        self.left = left
        self.right = left
def bottom_up_tree(depth):
    if depth > 0:
        return Tree(bottom_up_tree(depth - 1))
    return Tree()
def item_check(t):
    if t.left is not None:
        return 1 + item_check(t.left) + item_check(t.right)
    return 1
check = 0
d = 4
while d <= N:
    iterations = 2 ** (N - d + 4)
    c2 = 0
    for _ in range(iterations):
        c2 += item_check(bottom_up_tree(d))
    check += c2
    d += 2
print("trees %d" % check)
