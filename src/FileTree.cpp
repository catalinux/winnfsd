#include "FileTree.h"
#include <string>
#include <unordered_map>
#include <io.h>
#include <stdio.h>
#include <windows.h>
#include <sys/stat.h>
#include "tree.hh"
#include "conv.h"

static tree<FILE_ITEM> filesTree;
static tree<FILE_ITEM>::iterator topNode;

// Protected by the file table lock. Key by parent node so moving an entire
// directory only changes its own entry, not the paths of all its descendants.
using FileNode = tree_node_<FILE_ITEM>;
static std::unordered_map<FileNode*, std::unordered_map<std::string, FileNode*>> childrenByName;

static void UnindexChild(FileNode* node)
{
	auto parent = childrenByName.find(node->parent);
	if (parent == childrenByName.end()) return;
	parent->second.erase(node->data.path);
	if (parent->second.empty()) childrenByName.erase(parent);
}

static bool IsChildPath(const std::string &path, const std::string &parent)
{
	return !parent.empty() && path.size() > parent.size() &&
		path.compare(0, parent.size(), parent) == 0 &&
		(EndsInPathSeparator(parent) || path[parent.size()] == '\\');
}

static size_t ChildOffset(const std::string &parent)
{
	return parent.size() + (EndsInPathSeparator(parent) ? 0 : 1);
}

static void FreeNodeContents(tree_node_<FILE_ITEM>* node)
{
	childrenByName.erase(node);
	for (tree_node_<FILE_ITEM>* child = node->first_child; child; child = child->next_sibling)
		FreeNodeContents(child);
	delete[] node->data.path;
	delete[] node->data.handle;
}


FILE_ITEM CFileTree::AddItem(const char *absolutePath, unsigned char* handle)
{
	FILE_ITEM item = {};
	item.handle = handle;

	// If the tree is empty just add the new path as node on the top level.
	if (filesTree.empty()) {
		item.path = new char[strlen(absolutePath) + 1];
		strcpy_s(item.path, (strlen(absolutePath) + 1), absolutePath);
		item.nPathLen = strlen(item.path);

		filesTree.set_head(item);
		topNode = filesTree.begin();
	}
	else {
		// Check if the requested path belongs to an already registered parent node.
		std::string sPath(absolutePath);
		tree_node_<FILE_ITEM>* parentNode = findParentNodeFromRootForPath(absolutePath);
		std::string splittedPath = sPath.substr(PathSeparator(sPath) + 1);
		//printf("spl %s %s\n", splittedPath.c_str(), absolutePath);
		item.path = new char[splittedPath.length() + 1];
		strcpy_s(item.path, (splittedPath.length() + 1), splittedPath.c_str());
		item.nPathLen = (unsigned int)splittedPath.length();
		// If a parent was found use th parent.
		if (parentNode) {
			auto child = filesTree.append_child(tree<FILE_ITEM>::iterator_base(parentNode), item);
			childrenByName[parentNode].emplace(splittedPath, child.node);
		} else {
			// Node wasn't found - most likely a new root - add it to the top level.
			//printf("No parent node found for %s. Adding new sibbling.", absolutePath);
			delete[] item.path;
			item.path = new char[strlen(absolutePath) + 1];
			strcpy_s(item.path, (strlen(absolutePath) + 1), absolutePath);
			item.nPathLen = strlen(item.path);
			
			filesTree.insert(tree<FILE_ITEM>::iterator_base(topNode), item);
			topNode = filesTree.begin();
		}
	}

	DisplayTree(topNode.node, 0);

	return item;
}

void CFileTree::RemoveItem(const char *absolutePath)
{
	tree_node_<FILE_ITEM>* node = findNodeFromRootWithPath(absolutePath);
	if (node != NULL) {
		UnindexChild(node);
		FreeNodeContents(node);
		filesTree.erase(tree<FILE_ITEM>::iterator(node));
		topNode = filesTree.empty() ? tree<FILE_ITEM>::iterator() : filesTree.begin();
	}
	else {
		//printf("Do not find node for path : %s\n", absolutePath);
	}

	DisplayTree(topNode.node, 0);
}

std::vector<FileNode*> CFileTree::RootsUnder(const std::string &parent)
{
	std::vector<FileNode*> roots;
	for (tree<FILE_ITEM>::sibling_iterator it = filesTree.begin(); it != filesTree.end(); ++it)
		if (IsChildPath(it->path, parent)) roots.push_back(it.node);
	return roots;
}

void CFileTree::RenameItem(FileNode* node, const char *absolutePathTo)
{
	tree_node_<FILE_ITEM>* parentNode = findParentNodeFromRootForPath(absolutePathTo);

	if (parentNode != NULL && node != NULL) {
		bool temporaryChild = !parentNode->first_child;
		if (temporaryChild) {
			FILE_ITEM emptyItem = {};
			emptyItem.nPathLen = 0;
			emptyItem.path = new char[1]();
			filesTree.append_child(tree<FILE_ITEM>::iterator_base(parentNode), emptyItem);
		}
		tree<FILE_ITEM>::iterator firstChild = filesTree.begin(parentNode);
		UnindexChild(node);
		filesTree.move_after(firstChild, tree<FILE_ITEM>::iterator(node));
		if (temporaryChild) {
			delete[] firstChild->path;
			filesTree.erase(firstChild);
		}

		std::string sPath(absolutePathTo);
		std::string splittedPath = sPath.substr(PathSeparator(sPath) + 1);
		delete[] node->data.path;
		node->data.path = new char[splittedPath.length() + 1];
		strcpy_s(node->data.path, (splittedPath.length() + 1), splittedPath.c_str());
		node->data.nPathLen = (unsigned int)splittedPath.length();
		childrenByName[parentNode].emplace(splittedPath, node);
	}
	DisplayTree(topNode.node, 0);
}

tree_node_<FILE_ITEM>* CFileTree::FindFileItemForPath(const char *absolutePath)
{
	tree_node_<FILE_ITEM>* node = findNodeFromRootWithPath(absolutePath);
	if (node == NULL) {
		return NULL;
	}
	return node;
}

// Source and destination of a rename may belong to different exports.
// The cached root is only a hint, including when resolving a parent.
static bool SelectRoot(const std::string &path)
{
	if (!topNode.node) return false;
	if (path == topNode->path || IsChildPath(path, topNode->path)) return true;
	for (tree<FILE_ITEM>::sibling_iterator it = filesTree.begin(); it != filesTree.end(); ++it) {
		if (path == it->path || IsChildPath(path, it->path)) {
			topNode = it;
			return true;
		}
	}
	return false;
}

tree_node_<FILE_ITEM>* CFileTree::findNodeFromRootWithPath(const char *path)
{
	if (!path) return NULL;
	const std::string requested(path);
	if (!SelectRoot(requested)) return NULL;
	if (requested == topNode->path) return topNode.node;
	return findNodeWithPathFromNode(requested.c_str() + ChildOffset(topNode->path), topNode.node);
}

tree_node_<FILE_ITEM>* CFileTree::findNodeWithPathFromNode(const char *path, tree_node_<FILE_ITEM>* node)
{
	auto parent = childrenByName.find(node);
	if (parent == childrenByName.end()) return NULL;
	const std::string relative(path);
	const size_t separator = PathSeparator(relative, true);
	auto child = parent->second.find(relative.substr(0, separator));
	if (child == parent->second.end()) return NULL;
	if (separator == std::string::npos) return child->second;
	return findNodeWithPathFromNode(path + separator + 1, child->second);
}

tree_node_<FILE_ITEM>* CFileTree::findParentNodeFromRootForPath(const char *path) {
	if (!path) return NULL;
	const std::string requested(path);
	if (!SelectRoot(requested) || requested == topNode->path) return NULL;
	const std::string currentPath = requested.substr(ChildOffset(topNode->path));
	const size_t separator = PathSeparator(currentPath);
	if (separator == std::string::npos) {
		return topNode.node;
	} else {
		return findNodeWithPathFromNode(currentPath.substr(0, separator).c_str(), topNode.node);
	}
}

void CFileTree::GetNodeFullPath(tree_node_<FILE_ITEM>* node, std::string &path)
{
	path.append(node->data.path);
	tree_node_<FILE_ITEM>* parentNode = node->parent;
	while (parentNode != NULL)
	{
		if (*parentNode->data.path && !EndsInPathSeparator(parentNode->data.path)) path.insert(0, "\\");
		path.insert(0, parentNode->data.path);
		parentNode = parentNode->parent;
	}
}

void DisplayTree(tree_node_<FILE_ITEM>* node, int level)
{
	if (CFileTree::debug) {
		printf("\n\n\n<<<<<<<<<<<<<<<<<<<<<DISPLAY tree \n\n\n");
		tree<FILE_ITEM>::sibling_iterator  sib2 = filesTree.begin(node);
		tree<FILE_ITEM>::sibling_iterator  end2 = filesTree.end(node);
		while (sib2 != end2) {
			for (int i = 0; i < level; i++) {
				printf("  ");
			}
			if (tree<FILE_ITEM>::number_of_children(sib2) > 1) {
				DisplayTree(sib2.node, (level + 1));
			}
			++sib2;
		}
		printf("\n\n\n<<<<<<<<<<<<<<<<<<<<<End tree \n\n\n");
	}
}
