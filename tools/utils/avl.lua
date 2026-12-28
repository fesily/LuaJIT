local M = {}
local max = math.max

local function create_node(key, value)
  return {
    key = key,
    value = value,
    left = nil,
    right = nil,
    height = 1,
  }
end

local function height(node)
  if node == nil then
    return 0
  end
  return node.height
end

local function update_height(node)
  node.height = 1 + max(height(node.left), height(node.right))
end

local function get_balance(node)
  if node == nil then
    return 0
  end
  return height(node.left) - height(node.right)
end

local function rotate_left(node)
    local r_subtree = node.right;
    local rl_subtree = r_subtree.left;

    r_subtree.left = node;
    node.right = rl_subtree;

    update_height(node)
    update_height(r_subtree)

    return r_subtree;
end

local function rotate_right(node)
    local l_subtree = node.left
    local lr_subtree = l_subtree.right;

    l_subtree.right = node;
    node.left = lr_subtree;

    update_height(node)
    update_height(l_subtree)

    return l_subtree;
end

-- A deletion may shrink either subtree. Pick the rotation from the
-- children's balance factors, which also works for insertions.
local function rebalance(node)
  update_height(node)
  local balance = get_balance(node)
  if balance > 1 then
    if get_balance(node.left) < 0 then
      node.left = rotate_left(node.left)
    end
    return rotate_right(node)
  elseif balance < -1 then
    if get_balance(node.right) > 0 then
      node.right = rotate_right(node.right)
    end
    return rotate_left(node)
  end
  return node
end

function M.insert(node, key, value)
  assert(key, "Key can't be nil")
  if node == nil then
    return create_node(key, value)
  end

  if key < node.key then
    node.left = M.insert(node.left, key, value)
  elseif key > node.key then
    node.right = M.insert(node.right, key, value)
  else
    node.value = value
  end

  return rebalance(node)
end

function M.remove(node, key)
  if node == nil then return nil end
  if key < node.key then
    node.left = M.remove(node.left, key)
  elseif key > node.key then
    node.right = M.remove(node.right, key)
  elseif not node.left then
    return node.right
  elseif not node.right then
    return node.left
  else
    local successor = node.right
    while successor.left do successor = successor.left end
    node.key, node.value = successor.key, successor.value
    node.right = M.remove(node.right, successor.key)
  end
  return rebalance(node)
end

function M.floor(node, key)
  if node == nil then
    return nil, nil
  end
  -- Explicit match.
  if key == node.key then
    return node.key, node.value
  elseif key < node.key then
    return M.floor(node.left, key)
  elseif key > node.key then
    local right_key, value = M.floor(node.right, key)
    right_key = right_key or node.key
    value = value or node.value
    return right_key, value
  end
end

return M
